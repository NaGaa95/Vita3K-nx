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

// From Vita3K-Plus (nckstwrt), whose analysis the comments below are. Vista
// runs the guest's code natively, so the bytes are written with
// write_guest_code (code pages and the instruction cache).

#include <modules/guest_code_fixes.h>
#include <modules/module_parent.h>

#include <cpu/state.h>
#include <display/functions.h>
#include <display/state.h>
#include <emuenv/state.h>
#include <kernel/load_self.h>
#include <kernel/state.h>
#include <kernel/types.h>
#include <mem/functions.h>
#include <module/module.h>
#include <util/log.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace {

#ifndef VITA3K_IDENTITY_MEMORY
// The recompiler runs a translation of the guest's code: what it made from the bytes written here is dropped
static KernelState *code_kernel = nullptr;

bool write_guest_code(const MemState &mem, Address address, const void *data, uint32_t size) {
    uint8_t *const destination = Ptr<uint8_t>(address).get(mem);
    if (!destination)
        return false;
    std::memcpy(destination, data, size);
    if (code_kernel)
        code_kernel->invalidate_jit_cache(address, size);
    return true;
}
#endif

struct GuestCodeFix {
    const char *module; // what SceKernelModuleInfo::module_name starts with
    const char *description;
    const char *pattern; // hex bytes to find; ?? matches any byte
    const char *replacement; // hex bytes written over the start of the match; ?? keeps the byte that is there
};

constexpr const char *NFS_MOST_WANTED = "Hawaii_VITA";
constexpr const char *EPIC_MICKEY_2 = "LaunchPSVita_Final";
constexpr const char *DEAD_NATION = "Zombie";
constexpr const char *UPPERS = "UPPERS";
constexpr const char *SAO_HOLLOW_FRAGMENT = "pole2";
constexpr const char *JSTARS_VICTORY_VS = "OpVita";
constexpr const char *HYPERDEVOTION_NOIRE = "VitaMain";
constexpr const char *SENRAN_KAGURA_SV = "kaguraSV";
constexpr const char *SOUL_SACRIFICE = "efg";
constexpr const char *AW_VS_SAO = "rek_psp2"; // rek_psp2_release
constexpr const char *ONE_PIECE_UWR = "OPU3";
constexpr const char *ONE_PIECE_BB = "Op2";

// clang-format off
constexpr GuestCodeFix fixes[] = {
    // This is for libfios2 as shipped with Resistance: Burning Skies, Sonic & All-Stars Racing Transformed, Madden NFL 13 and
    // Need for Speed Most Wanted. "ExecuteChunk" drops the scheduler lock while it dispatches a chunk. On "would block" it puts
    // the chunk back and advances the scan cursor with cursor + 1. A kick that occurs in between (e.g. a zlib job finishing
    // sets the cursor to 0 and signals a scheduler that is not waiting yet) becomes 1, so the entry at queue position 0
    // is never looked at again. i.e. A finished decompression job stays queued holding the archive buffers and every later
    // read waits behind it. Later libfios2 builds guard the increment with a kick counter. Here the cursor only advances
    // while it is still non-zero.
    {
        "SceLibFios2",
        "scheduler no longer loses a kick while re-queueing a blocked chunk",
        "41 F2 7C 00 58 F8 00 20 40 46 39 1C ?? ?? ?? ?? " // movw r0,#0x107c; ldr.w r2,[r8,r0]; mov r0,r8; adds r1,r7,#0; bl insert
        "58 F8 04 00 01 30 48 F8 04 00 02 E0 28 1C ?? ?? ?? ?? " // ldr.w r0,[r8,r4]; adds r0,#1; str.w r0,[r8,r4]; b would_block; adds r0,r5,#0; bl lock
        "1E 20 C8 F2 82 00", // would_block: movs r0,#0x1e; movt r0,#0x8082
        "08 EB 04 06 B2 68 40 46 39 1C 00 BF ?? ?? ?? ?? " // add.w r6,r8,r4; ldr r2,[r6,#8]; mov r0,r8; adds r1,r7,#0; nop; bl insert
        "30 68 10 B1 01 30 30 60 00 BF", // ldr r0,[r6]; cbz r0,b; adds r0,#1; str r0,[r6]; nop (b would_block follows)
    },
    // This is for libsceavplayer as loaded from the firmware. sceAvPlayerJumpToTime reads the player state, posts the jump
    // to the controller thread and then sleeps in 100 us steps until the state differs from what it read, for as long as
    // it takes. The controller calls the game back when a jump completes, and Killzone Mercenary holds its own lock across
    // JumpToTime while its callback takes that same lock. If the callback for one jump arrives while the next JumpToTime
    // is waiting, the controller blocks on the lock, never takes the new jump and the wait never ends. On hardware the
    // callback lands within a few ms but here the controller can run late. The wait now gives up after 1000 checks and
    // returns success, so the game releases its lock, the callback finishes and the controller takes the queued jump. The
    // state getter the loop called (r0 + 0x50) is inlined to make room for the count.
    {
        "SceAvPlayer",
        "sceAvPlayerJumpToTime no longer waits forever for the player to take the jump",
        "DB F8 B0 00 DD E9 04 67 04 F0 BD FE 90 F9 00 40 " // ldr.w r0,[fp,#0xb0]; ldrd r6,r7,[sp,#0x10]; bl state; ldrsb.w r4,[r0]
        "3B 1C DB F8 B0 00 32 1C 05 21 05 F0 10 FF " // adds r3,r7,#0; ldr.w r0,[fp,#0xb0]; adds r2,r6,#0; movs r1,#5; bl post
        "00 28 02 DA 5F F0 FF 30 0C E0 " // cmp r0,#0; bge poll; movs.w r0,#-1; b epilogue
        "DB F8 B0 00 04 F0 AB FE 90 F9 00 00 A0 42 03 D1 " // poll: ldr.w r0,[fp,#0xb0]; bl state; ldrsb.w r0,[r0]; cmp r0,r4; bne done
        "64 20 0B F0 00 E8 F3 E7 06 98", // movs r0,#100; blx sceKernelDelayThread; b poll; done: ldr r0,[sp,#0x18]
        "DB F8 B0 00 DD E9 04 67 90 F9 50 40 " // ldr.w r0,[fp,#0xb0]; ldrd r6,r7,[sp,#0x10]; ldrsb.w r4,[r0,#0x50]
        "3B 1C 32 1C 05 21 05 F0 14 FF " // adds r3,r7,#0; adds r2,r6,#0; movs r1,#5; bl post
        "00 28 0D DB 40 F2 E8 35 " // cmp r0,#0; blt fail; movw r5,#1000
        "DB F8 B0 00 90 F9 50 00 A0 42 0A D1 01 3D 08 D0 " // poll: ldr.w r0,[fp,#0xb0]; ldrsb.w r0,[r0,#0x50]; cmp r0,r4; bne done; subs r5,#1; beq done
        "64 20 0B F0 04 E8 F3 E7 " // movs r0,#100; blx sceKernelDelayThread; b poll
        "5F F0 FF 30 02 E0 00 BF 00 BF 06 98", // fail: movs.w r0,#-1; b epilogue; nop; nop; done: ldr r0,[sp,#0x18]
    },
    // This is for Need for Speed Most Wanted. The colour of a picture of its menus goes through VZIP with the same register
    // twice, which ARM leaves undefined: the Vita keeps the upper half, the Switch the lower one, and the videos, the logo
    // and every other picture were drawn with the colour 0.
    {
        NFS_MOST_WANTED,
        "the pictures of the menus and the videos keep their colour",
        "01 BA 41 EC 11 1B B2 FF 81 11 B6 FF C0 01 A0 FF 50 0E 70 47", // rev r1,r0; vmov d1,r1,r1; vzip.8 d1,d1; vzip.16 q0,q0; vcvt.f32.u32 q0,q0,#32; bx lr
        "01 BA A0 EE 10 1B B2 FF 81 01 B6 FF 81 01 A0 FF 50 0E 70 47", // rev r1,r0; vdup.32 q0,r1; vzip.8 d0,d1; vzip.16 d0,d1; vcvt.f32.u32 q0,q0,#32; bx lr
    },
    // This is for Dead Nation. Its trophy thread opens the trophy context and handle, then unconditionally writes
    // state = 1 before waiting on its semaphore until state == 2. Meanwhile the main thread finishes its boot setup,
    // writes state = 2 and signals the semaphore, then waits for state == 3. On a faster CPU (or slow SD I/O while
    // parsing TROPHY.TRP), the main thread writes state = 2 first; the trophy thread then overwrites 2 back to 1,
    // consumes the semaphore signal, loops back to wait forever, and the loading screen never finishes. Nothing reads
    // state == 1, so leaving the state untouched avoids clobbering 2 while keeping the semaphore handshake intact.
    {
        "Zombie",
        "trophy thread no longer overwrites the registration request during boot",
        "01 20 C8 F8 08 00 08 F1 18 05 00 29 ?? D1 28 1C ?? ?? ?? ?? D8 F8 08 00 02 28 98 F8 0C 10 F4 D1", // movs r0,#1; str.w r0,[r8,#8]; add.w r5,r8,#24; cmp r1,#0; bne; adds r0,r5,#0; bl WaitSema; ldr.w r0,[r8,#8]; cmp r0,#2; ldrb.w r1,[r8,#12]; bne
        "00 BF 00 BF 00 BF", // nop; nop; nop
    },
};
// clang-format on

// -1 stands for ??
std::vector<int> parse_bytes(std::string_view text) {
    std::vector<int> bytes;
    for (size_t pos = 0; pos + 1 < text.size(); pos += 3)
        bytes.push_back(text[pos] == '?' ? -1 : std::stoi(std::string(text.substr(pos, 2)), nullptr, 16));
    return bytes;
}

// Where the executable segments of a module hold a pattern
std::vector<Address> find_code(const MemState &mem, const SceKernelModuleInfo &module, const std::vector<int> &pattern) {
    std::vector<Address> sites;
    for (const SceKernelSegmentInfo &segment : module.segments) {
        // executable segments only (perms holds the ELF flags; 1 = X)
        if ((segment.perms & 1) == 0 || !segment.vaddr || segment.memsz < pattern.size())
            continue;
        const uint8_t *const code = segment.vaddr.cast<const uint8_t>().get(mem);
        const auto matches = [](uint8_t byte, int expected) { return expected < 0 || byte == expected; };
        for (const uint8_t *it = code; (it = std::search(it, code + segment.memsz, pattern.begin(), pattern.end(), matches)) != code + segment.memsz; ++it)
            sites.push_back(segment.vaddr.address() + static_cast<Address>(it - code));
    }
    return sites;
}

// The 16 bits that a Thumb movw or movt loads
uint32_t mov_immediate(const MemState &mem, Address address) {
    uint16_t code[2];
    std::memcpy(code, Ptr<const uint8_t>(address).get(mem), sizeof(code));
    return (code[0] & 0xF) << 12 | (code[0] >> 10 & 1) << 11 | (code[1] >> 12 & 7) << 8 | (code[1] & 0xFF);
}

// The 32 bits that a Thumb movw and a movt load
uint32_t mov_value(const MemState &mem, Address low, Address high) {
    return mov_immediate(mem, low) | mov_immediate(mem, high) << 16;
}

bool is_module(const SceKernelModuleInfo &module, std::string_view name) {
    return std::string_view(module.module_name).starts_with(name);
}

// The frame limiter of Need for Speed Most Wanted (CgsSystem::FrameRateManager), times in microseconds
struct NfsFrameLimiter {
    uint32_t mode;
    uint32_t pad;
    uint64_t last_time;
    uint64_t elapsed;
    uint64_t tolerance;
    uint64_t step;
    int32_t last_steps;
    int32_t steps;
    int32_t extra_steps;
};
static_assert(offsetof(NfsFrameLimiter, step) == 32 && offsetof(NfsFrameLimiter, extra_steps) == 48);

// Where this version of the game keeps its frame rate, read from its code
struct {
    Address modules = 0; // its table of modules
    uint32_t steps[2] = {}; // the length of a step, normal and catching up, in its system module
    uint32_t limiter = 0; // in the game object
    uint32_t most_steps = 0; // in a frame, in the game object
} nfs;

// The limiter waits for one step of the game, 1/30 s, on the clock, so a faster vblank alone changed nothing. The engine
// also takes steps of 1/60 s. With 2 of them a frame at most, it would run in slow motion below 30 fps.
void find_nfs_frame_rate(EmuEnvState &emuenv, const SceKernelModuleInfo &module) {
    MemState &mem = emuenv.mem;
    const auto find_one = [&](std::string_view pattern) {
        const std::vector<Address> sites = find_code(mem, module, parse_bytes(pattern));
        return sites.size() == 1 ? sites.front() : 0;
    };
    // movw r0,#0x8889; movt r0,#0x3d08; vmov s16,r0; movw r0,#0x8889; movt r0,#0x3d08; str.w r0,[r4,step]; movs r5,#1; str.w r0,[r4,step]
    const Address step = find_one("48 F6 89 00 C3 F6 08 50 08 EE 10 0A 48 F6 89 00 C3 F6 08 50 C4 F8 ?? ?? 01 25 C4 F8 ?? ??");
    // movw r0,x; movt r0,x; movs r1,#2; str.w r1,[r9,r0]; movw r0,most_steps; movt r0,most_steps; strb.w r1,[r9,r0]
    const Address most = find_one("?? ?? ?? ?? C0 F2 ?? 00 02 21 49 F8 00 10 ?? ?? ?? ?? C0 F2 ?? 00 09 F8 00 10");
    // movw r1,modules; adds.w r0,r0,x; movt r1,modules; str r0,[r1,#0x38]; movw r0,x; str r5,[r1,#0x70]; movt r0,x
    const Address modules = find_one("?? ?? ?? ?? 10 F5 ?? ?? ?? ?? ?? ?? 88 63 ?? ?? ?? ?? 0D 67 C0 F2 ?? 00");
    const uint32_t x = most ? mov_value(mem, most, most + 4) : 0;
    const uint32_t most_steps = most ? mov_value(mem, most + 14, most + 18) : 0;
    if (!step || !most || !modules || most_steps != x + 5) {
        LOG_WARN("{}: another version, it stays at 30 fps", module.module_name);
        return;
    }
    const auto stored_at = [&mem](Address store) { return *Ptr<const uint16_t>(store + 2).get(mem) & 0xFFFu; };
    nfs = { .modules = mov_value(mem, modules, modules + 8), .steps = { stored_at(step + 20), stored_at(step + 26) }, .limiter = x - 60, .most_steps = most_steps };
    // Each step waits for a vblank (sceTouchRead), and its videos keep to the clock: with the vblank at 60 Hz they fell to 20 fps
    emuenv.display.rest_in_videos = false;
    if (emuenv.display.vblank_rate <= 60)
        return;

    constexpr uint16_t one_60th = 0x4088; // movt r0,#0x3c88
    constexpr uint16_t three_steps[] = { 0x3005, 0x2103, 0xF809, 0x1000, 0xF3AF, 0x8000 }; // adds r0,#5; movs r1,#3; strb.w r1,[r9,r0]; nop.w
    if (write_guest_code(mem, most + 14, three_steps, sizeof(three_steps)) && write_guest_code(mem, step + 6, &one_60th, sizeof(one_60th))
        && write_guest_code(mem, step + 18, &one_60th, sizeof(one_60th)))
        LOG_INFO("{}: 60 fps (guest code fix at 0x{:08X})", module.module_name, step);
    else
        LOG_ERROR("{}: writing the guest code at 0x{:08X} failed", module.module_name, step);
}

// Where a Thumb bl goes
Address call_target(const MemState &mem, Address address) {
    uint16_t code[2];
    std::memcpy(code, Ptr<const uint8_t>(address).get(mem), sizeof(code));
    const uint32_t sign = code[0] >> 10 & 1;
    const uint32_t i1 = ~(code[1] >> 13 ^ sign) & 1;
    const uint32_t i2 = ~(code[1] >> 11 ^ sign) & 1;
    const uint32_t offset = (sign ? 0xFF000000 : 0) | i1 << 23 | i2 << 22 | (code[0] & 0x3FF) << 12 | (code[1] & 0x7FF) << 1;
    return address + 4 + offset;
}

// Whether a Thumb instruction at address is movw (opcode 0xF240) or movt (opcode 0xF2C0) into reg
bool is_mov(const MemState &mem, Address address, uint32_t opcode, uint32_t reg) {
    uint16_t code[2];
    std::memcpy(code, Ptr<const uint8_t>(address).get(mem), sizeof(code));
    return (code[0] & 0xFBF0) == opcode && (code[1] & 0x8F00) == (reg << 8);
}

// The register a Thumb movw or movt writes to
uint32_t mov_reg(const MemState &mem, Address address) {
    uint16_t code[2];
    std::memcpy(code, Ptr<const uint8_t>(address).get(mem), sizeof(code));
    return code[1] >> 8 & 0xF;
}

// IEEE-754 bit pattern of a single-precision float
uint32_t float_bits(float value) {
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

// Encodes a Thumb movw (opcode 0xF240) or movt (opcode 0xF2C0) into reg
std::array<uint16_t, 2> thumb_mov(uint32_t opcode, uint32_t reg, uint32_t value) {
    return {
        static_cast<uint16_t>(opcode | (value >> 11 & 1) << 10 | (value >> 12 & 0xF)),
        static_cast<uint16_t>((value >> 8 & 7) << 12 | (reg & 0xF) << 8 | (value & 0xFF)),
    };
}

// Thumb code that jumps to ARM code or calls it, through ip
std::array<uint16_t, 5> branch_code(Address target, bool call) {
    const auto low = thumb_mov(0xF240, 12, target & 0xFFFF);
    const auto high = thumb_mov(0xF2C0, 12, target >> 16);
    return { low[0], low[1], high[0], high[1], static_cast<uint16_t>(call ? 0x47E0 : 0x4760) }; // movw ip; movt ip; blx ip or bx ip
}

// Replaces "movw rT,#0x8889; ...; movt rT,#0x3d08; ...; vmov sD,rT" with "movw rT,lo(dt); ...; movt rT,hi(dt); ...; vldr sD,[rT]"
bool patch_dt_load(MemState &mem, Address movw_at, Address movt_at, Address vmov_at, Address dt_addr) {
    uint16_t vmov[2];
    std::memcpy(vmov, Ptr<const uint8_t>(vmov_at).get(mem), sizeof(vmov));
    if ((vmov[0] & 0xFFF0) != 0xEE00 || (vmov[1] & 0x0F7F) != 0x0A10)
        return false;
    const uint32_t rt = vmov[1] >> 12 & 0xF;
    const uint32_t sd = (vmov[0] & 0xF) << 1 | (vmov[1] >> 7 & 1);
    if (!is_mov(mem, movw_at, 0xF240, rt) || !is_mov(mem, movt_at, 0xF2C0, rt) || mov_value(mem, movw_at, movt_at) != 0x3D088889u)
        return false;
    const auto low = thumb_mov(0xF240, rt, dt_addr & 0xFFFF);
    const auto high = thumb_mov(0xF2C0, rt, dt_addr >> 16);
    const std::array<uint16_t, 2> vldr = {
        static_cast<uint16_t>(0xED90 | (sd & 1) << 6 | rt),
        static_cast<uint16_t>((sd >> 1) << 12 | 0x0A00),
    };
    return write_guest_code(mem, movw_at, low.data(), sizeof(low))
        && write_guest_code(mem, movt_at, high.data(), sizeof(high))
        && write_guest_code(mem, vmov_at, vldr.data(), sizeof(vldr));
}

// Whether the ARM instruction at address is an unconditional movw (top = false) or movt (top = true) into reg
bool is_arm_mov(const MemState &mem, Address address, bool top, uint32_t reg) {
    const uint32_t code = *Ptr<const uint32_t>(address).get(mem);
    return (code & 0xFFF0F000u) == ((top ? 0xE3400000u : 0xE3000000u) | reg << 12);
}

// The 32 bits that an ARM movw and a movt load
uint32_t arm_mov_value(const MemState &mem, Address low, Address high) {
    const auto immediate = [&mem](Address address) {
        const uint32_t code = *Ptr<const uint32_t>(address).get(mem);
        return (code >> 4 & 0xF000u) | (code & 0xFFFu);
    };
    return immediate(low) | immediate(high) << 16;
}

// Encodes an unconditional ARM movw (top = false) or movt (top = true) into reg
uint32_t arm_mov(bool top, uint32_t reg, uint32_t value) {
    return (top ? 0xE3400000u : 0xE3000000u) | (value & 0xF000u) << 4 | (reg & 0xFu) << 12 | (value & 0xFFFu);
}

// ARM code that calls code through ip: movw ip; movt ip; blx ip
std::array<uint32_t, 3> arm_call_code(Address target) {
    return { arm_mov(false, 12, target & 0xFFFF), arm_mov(true, 12, target >> 16), 0xE12FFF3Cu };
}

// Disney Epic Mickey 2 caps itself to 30 fps through NiApplication::SetMaxFrameRate(30.0f), which stores 1/fps in
// m_fMinFramePeriod, and steps Havok and its spring integrators at a fixed 30 Hz PhysicsUpdateRate without interpolating
// the character controller between physics steps. Switching m_fMinFramePeriod to 1/60 s and updating the physics world's
// fixed step, fixed-FPS global and spring step to 60 Hz when the vblank is above 60 Hz keeps both rendering and player
// movement smooth at 60 fps.
struct {
    Address app = 0; // NiApplication instance passed to SetMaxFrameRate
    uint32_t min_period = 0; // offset of m_fMinFramePeriod inside NiApplication
    Address game_world = 0; // pointer to the active game world
    uint32_t physics_off = 0; // offset of PhysicsWorldWrapper* inside the game world
    uint32_t step_off = 0; // offset of m_fFixedStep inside PhysicsWorldWrapper
    Address time_scale = 0; // current gameplay time scale (slow-motion / normal)
    Address fixed_fps = 0; // global uint32_t PhysicsUpdateRate (30 or 60)
    Address spring_step = 0; // global float fixed step for spring integrators
} epic_mickey;

void find_epic_mickey_frame_rate(EmuEnvState &emuenv, const SceKernelModuleInfo &module) {
    MemState &mem = emuenv.mem;
    const auto find_one = [&](std::string_view pattern) {
        const std::vector<Address> sites = find_code(mem, module, parse_bytes(pattern));
        return sites.size() == 1 ? sites.front() : 0;
    };
    // NiApplication::SetMaxFrameRate: movw r1,#0xc5ac; movt r1,#0x3727; vmov s1,r1; vcmp.f32 s0,s1; vmrs APSR_nzcv,fpscr; bmi +6; vmov.f32 s1,#1.0; vdiv.f32 s1,s1,s0; vstr s1,[r0,#imm]; bx lr
    const Address site = find_one(
        "4C F2 AC 51 C3 F2 27 71 00 EE 90 1A B4 EE 60 0A F1 EE 10 FA 03 D4 F7 EE 00 0A C0 EE 80 0A C0 ED ?? 0A 70 47");
    if (!site)
        return;
    const uint32_t min_period = static_cast<uint32_t>(*Ptr<const uint8_t>(site + 32).get(mem)) * 4u;
    const Address stub = create_hle_stub(mem, 0xB5060527, "epicMickeySetMaxFrameRate");
    const auto jump = branch_code(stub, false);
    if (!stub || !write_guest_code(mem, site, jump.data(), sizeof(jump)))
        return;

    epic_mickey = { .app = 0, .min_period = min_period };

    // Sole caller of PhysicsWorldWrapper::Update: loads *(game_world)->physics_off into r0 before stepping Havok
    const Address phys_site = find_one(
        "10 B5 82 B0 ?? ?? ?? ?? ?? ?? ?? ?? 00 68 D0 F8 ?? ?? 00 28 20 D0 ?? ?? ?? ?? ?? ?? ?? ?? "
        "09 68 C9 68 00 91 39 B1 04 31 51 E8 00 2F 01 32 41 E8 00 23 00 2B F8 D1 00 A9");
    // ApplyPendingTimeScale: updates physics->m_fFixedStep = pending / fixed_fps and stores pending to time_scale
    const Address ts_site = find_one(
        "00 21 90 ED ?? 0A 00 EE 90 1A B4 EE 60 0A F1 EE 10 FA 00 DC 1F E0 ?? ?? ?? ?? ?? ?? ?? ?? "
        "09 68 71 B1 00 EE 90 1A ?? ?? ?? ?? ?? ?? ?? ?? 09 68 F8 EE 60 0A D1 F8 ?? 10 C0 EE 20 0A "
        "C1 ED ?? 0A ?? ?? ?? ?? ?? ?? ?? ?? 81 ED 00 0A");
    if (phys_site && ts_site
        && is_mov(mem, phys_site + 4, 0xF240, 0) && is_mov(mem, phys_site + 8, 0xF2C0, 0)
        && is_mov(mem, ts_site + 22, 0xF240, 1) && is_mov(mem, ts_site + 26, 0xF2C0, 1)
        && is_mov(mem, ts_site + 38, 0xF240, 1) && is_mov(mem, ts_site + 42, 0xF2C0, 1)
        && is_mov(mem, ts_site + 64, 0xF240, 1) && is_mov(mem, ts_site + 68, 0xF2C0, 1)) {
        const Address game_world = mov_value(mem, phys_site + 4, phys_site + 8);
        const uint16_t phys_ldr = *Ptr<const uint16_t>(phys_site + 16).get(mem);
        const uint32_t physics_off = phys_ldr & 0xFFFu;
        const uint32_t ts_phys_off = *Ptr<const uint16_t>(ts_site + 54).get(mem) & 0xFFFu;
        const uint32_t step_off = static_cast<uint32_t>(*Ptr<const uint8_t>(ts_site + 62).get(mem)) * 4u;
        if ((phys_ldr >> 12) == 0 && mov_value(mem, ts_site + 38, ts_site + 42) == game_world && ts_phys_off == physics_off) {
            const Address fixed_fps = mov_value(mem, ts_site + 22, ts_site + 26);
            const Address time_scale = mov_value(mem, ts_site + 64, ts_site + 68);
            Address spring_step = 0;
            // PhysicsUpdateRate initialization: stores fixed_fps, physics->m_fFixedStep and calls set_spring_step(1/fps)
            const Address init_site = find_one(
                "F7 EE 00 0A BC EE C0 1A ?? ?? ?? ?? ?? ?? ?? ?? 00 68 ?? ?? ?? ?? 80 EE 80 0A ?? ?? ?? ?? "
                "11 EE 10 2A D0 F8 ?? 00 0A 60 80 ED ?? 0A ?? ?? ?? ??");
            if (init_site && is_mov(mem, init_site + 8, 0xF240, 0) && is_mov(mem, init_site + 12, 0xF2C0, 0)
                && mov_value(mem, init_site + 8, init_site + 12) == game_world) {
                const Address setter = call_target(mem, init_site + 44);
                constexpr uint16_t setter_tail[] = { 0xED80, 0x0A00, 0x4770 }; // vstr s0,[r0]; bx lr
                if (is_valid_addr_range_size(mem, setter, 14) && is_mov(mem, setter, 0xF240, 0) && is_mov(mem, setter + 4, 0xF2C0, 0)
                    && std::memcmp(Ptr<const uint8_t>(setter + 8).get(mem), setter_tail, sizeof(setter_tail)) == 0)
                    spring_step = mov_value(mem, setter, setter + 4);
            }
            const Address phys_stub = create_hle_stub(mem, 0xA73D9E21, "epicMickeyPhysicsWorld");
            const auto call = branch_code(phys_stub, true);
            const uint16_t hook_code[] = { call[0], call[1], call[2], call[3], call[4], 0xF3AF, 0x8000 }; // call; nop.w
            if (phys_stub && write_guest_code(mem, phys_site + 4, hook_code, sizeof(hook_code))) {
                epic_mickey.game_world = game_world;
                epic_mickey.physics_off = physics_off;
                epic_mickey.step_off = step_off;
                epic_mickey.time_scale = time_scale;
                epic_mickey.fixed_fps = fixed_fps;
                epic_mickey.spring_step = spring_step;
            }
        }
    }

    LOG_INFO("{}: 60 fps with the vblank above 60 Hz (guest code fix at 0x{:08X}{})", module.module_name, site,
        epic_mickey.game_world ? ", 60 Hz physics" : "");
}

// Gravity Rush steps its simulation, Havok world and 75 kHz game clock from three adjacent globals in .data
// ({ float dt = 1/30, float fps = 30, uint32_t ticks = 2500 }), so a 120 Hz vblank alone ran the game at double speed.
// A per-frame hook at the top of the main loop switches those globals (and toggles code-embedded 30 Hz constants such as
// Lua wait ticks, polydemo/animation 2500-tick steps, UI animation speed, screen fade counts, scripted actor movers and
// per-frame player/world velocity damping) between 60 fps and 30 fps following active_vblank_rate, while call sites that
// still loaded 1/30 as an immediate are rewritten to read the dt global.
struct TogglePatch {
    Address at = 0;
    uint8_t size = 0;
    std::array<uint8_t, 16> slow{};
    std::array<uint8_t, 16> fast{};
};

struct {
    Address dt = 0; // { float dt, float fps, uint32_t ticks } in .data
    Address flag = 0; // byte cleared at the top of the main loop
    bool fast = false;
    std::vector<TogglePatch> toggles;
} gravity_rush;

void find_gravity_rush_frame_rate(EmuEnvState &emuenv, const SceKernelModuleInfo &module) {
    MemState &mem = emuenv.mem;
    const auto find_one = [&](std::string_view pattern) {
        const std::vector<Address> sites = find_code(mem, module, parse_bytes(pattern));
        return sites.size() == 1 ? sites.front() : 0;
    };
    // StepWorld: push {r4,lr}; sub sp,#8; add r4,sp,#0; adds r0,r4,#0; bl lock; movw/movt r0,dt; vldr s0,[r0]; movw r1,..; adds r0,r4,#0; movt r1,..; bl step; adds r0,r4,#0; bl unlock; add sp,#8; pop {r4,pc}
    const Address step = find_one("10 B5 82 B0 00 AC 20 1C ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 90 ED 00 0A ?? ?? ?? ?? 20 1C ?? ?? ?? ?? ?? ?? ?? ?? 20 1C ?? ?? ?? ?? 02 B0 10 BD");
    // MainLoop top: ldr r3,[r1]; movs r6,#30; cmp r3,#0; beq +0x1a; asrs r0,r3,#31; subs r0,r0,r3; movw r1,..; lsr.w r0,r0,#31; movt r1,..; strb r0,[r1]; movw/movt r0,..; str r4,[r0]; movw/movt r0,flag; strb r4,[r0]
    const Address loop = find_one("0B 68 1E 26 00 2B 0D D0 D8 17 C0 1A ?? ?? ?? ?? 4F EA D0 70 ?? ?? ?? ?? 08 70 ?? ?? ?? ?? ?? ?? ?? ?? 04 60 ?? ?? ?? ?? ?? ?? ?? ?? 04 70");
    // MainLoop 64-bit clock: movw r0,ticks; movw r2,clock; movt r0,ticks; ldr r0,[r0]; movt r2,clock; ldmia r2,{r8,r9}; movs r1,#0; adds r0,r8,r0; adc r1,r9,r1; stmia r2,{r0,r1}
    const Address clock = find_one("?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 00 68 ?? ?? ?? ?? 92 E8 00 03 00 21 18 EB 00 00 49 EB 01 01 82 E8 03 00");
    if (!step || !loop || !clock)
        return;

    const Address hook = loop + 36;
    if (!is_mov(mem, step + 12, 0xF240, 0) || !is_mov(mem, step + 16, 0xF2C0, 0)
        || !is_mov(mem, clock, 0xF240, 0) || !is_mov(mem, clock + 8, 0xF2C0, 0)
        || !is_mov(mem, hook, 0xF240, 0) || !is_mov(mem, hook + 4, 0xF2C0, 0))
        return;

    const Address dt = mov_value(mem, step + 12, step + 16);
    const Address ticks = mov_value(mem, clock, clock + 8);
    const Address flag = mov_value(mem, hook, hook + 4);
    if (ticks != dt + 8 || !is_valid_addr_range_size(mem, dt, 12) || !is_valid_addr_range_size(mem, flag, 1))
        return;
    if (*Ptr<const uint32_t>(dt).get(mem) != 0x3D088889u
        || *Ptr<const uint32_t>(dt + 4).get(mem) != 0x41F00000u
        || *Ptr<const uint32_t>(dt + 8).get(mem) != 2500u)
        return;

    const Address stub = create_hle_stub(mem, 0xC351BFAB, "gravityRushSyncRate");
    const auto call = branch_code(stub, true);
    if (!stub || !write_guest_code(mem, hook, call.data(), sizeof(call)))
        return;

    struct DtSite {
        const char *pattern;
        uint32_t movw_off;
        uint32_t movt_off;
        uint32_t vmov_off;
        size_t expected;
    };
    // clang-format off
    constexpr DtSite dt_sites[] = {
        // Havok hkpMotion::applyTorque wrapper (applyForce's callers already pre-multiply by g_dt)
        { "D4 F8 E0 00 48 F6 89 02 D0 F8 64 C0 C3 F6 08 52 14 F1 E0 00 0B F1 00 01 00 EE 10 2A E0 47", 4, 12, 24, 1 },
        // Per-frame 75 kHz tick delta conversions (time_scale * dt * 3000 * 25)
        { "48 F6 89 00 C3 F6 08 50 00 EE 10 0A ?? ?? ?? ?? ?? ?? ?? ?? D0 ED 01 0A 5F F4 00 40 C4 F2 3B 50", 0, 4, 8, 1 },
        { "70 B5 48 F6 89 01 ?? ?? ?? ?? C3 F6 08 51 00 EE 90 1A ?? ?? ?? ?? 92 ED 01 0A 5F F4 00 41 C4 F2 3B 51", 2, 10, 14, 1 },
        { "30 B5 83 B0 48 F6 89 01 C3 F6 08 51 00 EE 10 1A ?? ?? ?? ?? ?? ?? ?? ?? D1 ED 01 0A 5F F4 00 41 C4 F2 3B 51", 4, 8, 12, 2 },
        // Path/spline speed integration
        { "EE 6B 95 ED 03 0A 48 F6 89 01 D4 F8 A4 21 C3 F6 08 51 D6 F8 08 C0 01 EE 10 1A D4 ED 68 1A 11 1C", 6, 14, 22, 1 },
        // Subtitle/caption timer, UI countdown timer, UI fade timer
        { "00 D1 65 E0 48 F6 89 00 C3 F6 08 50 00 EE 90 0A 41 F2 6F 20 C3 F6 83 20 01 EE 10 0A 30 EE", 4, 8, 12, 1 },
        { "80 ED 00 0A 31 E0 48 F6 89 00 C3 F6 08 50 00 EE 90 0A 00 20 30 EE 60 0A 00 EE 90 0A", 6, 10, 14, 1 },
        { "00 DA 16 E0 48 F6 89 00 B0 EE 00 2A C3 F6 08 50 01 EE 10 0A 31 EE 81 1A B4 EE", 4, 12, 16, 1 },
        // Gem spawner, NPC spawner, entity and breakable model steppers
        { "D4 F8 50 01 48 F6 89 01 C3 F6 08 51 00 EE 10 1A ?? ?? ?? ?? 10 BD 30 B5", 4, 8, 12, 1 },
        { "00 28 07 D0 48 F6 89 01 C3 F6 08 51 00 EE 10 1A ?? ?? ?? ?? 10 BD", 4, 8, 12, 1 },
        { "?? ?? ?? ?? 48 F6 89 00 C3 F6 08 50 00 EE 10 0A 14 F5 C2 71 28 1C ?? ?? ?? ??", 4, 8, 12, 1 },
        { "A9 68 0A 69 00 2A 0B D0 48 F6 89 00 C3 F6 08 50 00 EE 10 0A 10 31 01 A8 ?? ?? ?? ??", 8, 12, 16, 1 },
    };
    // clang-format on

    size_t patched = 0;
    for (const DtSite &site : dt_sites) {
        const std::vector<Address> hits = find_code(mem, module, parse_bytes(site.pattern));
        if (hits.size() != site.expected)
            continue;
        for (Address hit : hits) {
            if (patch_dt_load(mem, hit + site.movw_off, hit + site.movt_off, hit + site.vmov_off, dt))
                ++patched;
        }
    }

    std::vector<TogglePatch> toggles;
    const auto add_toggle = [&](Address at, const void *slow_bytes, const void *fast_bytes, uint8_t size) {
        TogglePatch patch{ .at = at, .size = size };
        std::memcpy(patch.slow.data(), slow_bytes, size);
        std::memcpy(patch.fast.data(), fast_bytes, size);
        toggles.push_back(patch);
    };
    const auto add_movw_toggle = [&](Address at, uint32_t expected_slow, uint32_t fast_val) {
        const uint32_t reg = mov_reg(mem, at);
        if (!is_mov(mem, at, 0xF240, reg) || mov_immediate(mem, at) != expected_slow)
            return;
        const auto slow = thumb_mov(0xF240, reg, expected_slow);
        const auto fast = thumb_mov(0xF240, reg, fast_val);
        add_toggle(at, slow.data(), fast.data(), sizeof(slow));
    };
    const auto add_float_toggle = [&](Address movw_at, Address movt_at, float expected_slow, float fast_val) {
        const uint32_t reg = mov_reg(mem, movw_at);
        const uint32_t slow_bits = float_bits(expected_slow);
        const uint32_t fast_bits = float_bits(fast_val);
        if (!is_mov(mem, movw_at, 0xF240, reg) || !is_mov(mem, movt_at, 0xF2C0, reg)
            || mov_value(mem, movw_at, movt_at) != slow_bits)
            return;
        const auto lo_s = thumb_mov(0xF240, reg, slow_bits & 0xFFFF);
        const auto lo_f = thumb_mov(0xF240, reg, fast_bits & 0xFFFF);
        const auto hi_s = thumb_mov(0xF2C0, reg, slow_bits >> 16);
        const auto hi_f = thumb_mov(0xF2C0, reg, fast_bits >> 16);
        add_toggle(movw_at, lo_s.data(), lo_f.data(), sizeof(lo_s));
        add_toggle(movt_at, hi_s.data(), hi_f.data(), sizeof(hi_s));
    };

    // Lua coroutine wait(seconds) scheduler: decrements wait timer by 2500 ticks per frame (subs.w #452; subs.w #2048)
    if (const Address lua_wait = find_one("E3 6F 00 2B 05 DD B3 F5 E2 70 B0 F5 00 60 E0 67 70 BD")) {
        constexpr uint16_t fast_sub[] = { 0xF2A3, 0x40E2, 0xF3AF, 0x8000 }; // subw r0,r3,#1250; nop.w
        add_toggle(lua_wait + 6, Ptr<const uint8_t>(lua_wait + 6).get(mem), fast_sub, sizeof(fast_sub));
    }

    // 3D in-game cutscene (polydemo) and animation steppers with hardcoded 2500-tick increments
    if (const Address pd_init = find_one("D4 ED 71 0A 40 F6 C4 10 40 42 00 EE 10 0A 00 20 D4 F8 88 12"))
        add_movw_toggle(pd_init + 4, 2500, 1250);
    if (const Address pd_step = find_one("00 2A 4F F0 00 02 0D DA 40 F6 C4 11 00 EE 10 1A D4 ED 71 0A B8 EE C0 0A 20 EE 80 0A"))
        add_movw_toggle(pd_step + 8, 2500, 1250);
    if (const Address anim_part = find_one("40 F6 C4 10 1F 90 08 F1 08 0B 1F A9 58 46 ?? ?? ?? ?? 58 46 01 21"))
        add_movw_toggle(anim_part, 2500, 1250);
    if (const Address anim_split = find_one("D4 F8 50 02 14 F5 D0 75 10 F5 E2 70 10 F5 00 60 C4 F8 50 02 28 1C")) {
        constexpr uint16_t fast_add[] = { 0xF200, 0x40E2, 0xF3AF, 0x8000 }; // addw r0,r0,#1250; nop.w
        add_toggle(anim_split + 8, Ptr<const uint8_t>(anim_split + 8).get(mem), fast_add, sizeof(fast_add));
    }
    if (const Address anim_a = find_one("40 F6 C4 10 61 6D 00 29 00 90 09 D0 14 F1 4C 05 00 A9 28 1C"))
        add_movw_toggle(anim_a, 2500, 1250);
    if (const Address anim_b = find_one("40 F6 C4 10 D4 F8 64 11 00 29 00 90 09 D0 14 F5 AE 75 00 A9 28 1C"))
        add_movw_toggle(anim_b, 2500, 1250);

    // HUD / menu / comic animation stepper: scale forward AnimStep (25.0 -> 12.5) and both forward/reverse double timers
    const Address ui_fwd = find_one(
        "00 EE 90 0A B3 EE 09 1A 00 20 20 EE 20 0A E8 60 13 A9 20 EE 01 0A 20 1C BD EE C0 0A 10 EE 10 2A 13 92 "
        "?? ?? ?? ?? 20 1C 01 21 ?? ?? ?? ?? 95 ED 02 0A 95 ED 0A 1B B7 EE C0 0A 31 EE 00 0B 85 ED 0A 0B 4D E0");
    const Address ui_rev = find_one("95 ED 02 1A B7 EE C1 1A 30 EE 01 0B 85 ED 0A 0B 00 20 95 ED 02 0A 00 EE 90 0A");
    if (ui_fwd && ui_rev) {
        const Address ui_stub = create_hle_stub(mem, 0xE419C2B3, "gravityRushUiStep");
        const auto ui_call = branch_code(ui_stub, true);
        const uint16_t fwd_code[] = { 0x1C28, ui_call[0], ui_call[1], ui_call[2], ui_call[3], ui_call[4], 0xF3AF, 0x8000, 0xF3AF, 0x8000 };
        const uint16_t rev_code[] = { 0x1C28, ui_call[0], ui_call[1], ui_call[2], ui_call[3], ui_call[4], 0xF3AF, 0x8000 };
        if (ui_stub && write_guest_code(mem, ui_fwd + 46, fwd_code, sizeof(fwd_code))
            && write_guest_code(mem, ui_rev, rev_code, sizeof(rev_code))) {
            constexpr uint16_t mult_12_5[] = { 0xEEB2, 0x1A09 }; // vmov.f32 s2,#12.5
            add_toggle(ui_fwd + 4, Ptr<const uint8_t>(ui_fwd + 4).get(mem), mult_12_5, sizeof(mult_12_5));
        }
    }

    // Screen fade frame counts: duration * 30.0f -> fixed-point vcvt.u32.f32 s0,s0,#1 (exact * 60.0f) at 60 fps
    const std::vector<Address> fades = find_code(mem, module, parse_bytes(
        "B3 EE 0E 0A 14 F1 10 00 28 EE 00 0A BC EE C0 0A 10 EE 10 1A 21 62 20 F9 0F 0A 04 F9 0F 0A"));
    if (fades.size() == 2) {
        constexpr uint16_t vcvt_x2[] = { 0xEEBF, 0x0AEF }; // vcvt.u32.f32 s0,s0,#1
        for (Address fade : fades)
            add_toggle(fade + 12, Ptr<const uint8_t>(fade + 12).get(mem), vcvt_x2, sizeof(vcvt_x2));
    }

    // HUDTimer::Update (challenge / race timers): ticks in 1/3000 s units (+/- 100 per frame at 30 fps -> +/- 50 at 60 fps)
    if (const Address hud_timer = find_one(
            "96 F8 FA 00 00 28 07 D0 ?? ?? ?? ?? ?? ?? ?? ?? 01 68 64 31 01 60 19 E0 "
            "?? ?? ?? ?? ?? ?? ?? ?? 01 68 64 39 00 EE 10 1A 00 22 00 EE 90 2A 01 60")) {
        constexpr uint16_t add_50 = 0x3132; // adds r1,#50
        constexpr uint16_t sub_50 = 0x3932; // subs r1,#50
        add_toggle(hud_timer + 18, Ptr<const uint8_t>(hud_timer + 18).get(mem), &add_50, sizeof(add_50));
        add_toggle(hud_timer + 34, Ptr<const uint8_t>(hud_timer + 34).get(mem), &sub_50, sizeof(sub_50));
    }

    // The two ApplyForce callers that pass constant buoyancy/lift per frame (-3*m and -5*m without g_dt)
    if (const Address lift3 = find_one("80 EF 50 20 04 A9 40 46 F8 EE 08 0A 20 EE 20 0A F0 EE 40 2A 8D ED 04 2B")) {
        constexpr uint16_t half_lift3[] = { 0xEEFF, 0x0A08 }; // vmov.f32 s1,#-1.5
        add_toggle(lift3 + 8, Ptr<const uint8_t>(lift3 + 8).get(mem), half_lift3, sizeof(half_lift3));
    }
    if (const Address lift5 = find_one("F9 EE 04 0A 14 A9 20 EE 20 0A 20 1C 80 EF 50 20 F0 EE 40 2A 8D ED 14 2B")) {
        constexpr uint16_t half_lift5[] = { 0xEEF8, 0x0A04 }; // vmov.f32 s1,#-2.5
        add_toggle(lift5, Ptr<const uint8_t>(lift5).get(mem), half_lift5, sizeof(half_lift5));
    }

    // Kat's velocity damping helper: replace redundant vdup.32 d0,d1[1] with nop.w (30 fps) / vsqrt.f32 s3,s3 (60 fps)
    if (const Address damp_fn = find_one("BC FF 01 0C 21 F9 0F 2A 10 1C B4 FF 40 0C 02 FF 50 0D 01 F9 0F 0A 70 47")) {
        constexpr uint16_t vdup_q0_s3[] = { 0xFFBC, 0x0C41 }; // vdup.32 q0,d1[1]
        constexpr uint16_t nop_w[] = { 0xF3AF, 0x8000 };
        constexpr uint16_t vsqrt_s3[] = { 0xEEF1, 0x1AE1 }; // vsqrt.f32 s3,s3
        if (write_guest_code(mem, damp_fn + 10, vdup_q0_s3, sizeof(vdup_q0_s3))
            && write_guest_code(mem, damp_fn, nop_w, sizeof(nop_w)))
            add_toggle(damp_fn, nop_w, vsqrt_s3, sizeof(nop_w));
    }

    // Kitten::UpdateMove no-stick lateral damping ([kitten+0x1dc]): vldr s2,[r4,#476]; nop.w (30 fps) / vsqrt.f32 s2,s2 (60 fps)
    if (const Address s = find_one("02 FF 02 2D 14 F5 EE 70 A0 F9 8F 1C 02 EF 00 0D 9D ED 04 2B B4 FF 40 4C 9D ED 06 3B")) {
        constexpr uint16_t vldr_s2[] = { 0xED94, 0x1A77 }; // vldr s2,[r4,#476]
        constexpr uint16_t nop_w[] = { 0xF3AF, 0x8000 };
        constexpr uint16_t vsqrt_s2[] = { 0xEEB1, 0x1AC1 }; // vsqrt.f32 s2,s2
        if (write_guest_code(mem, s + 4, vldr_s2, sizeof(vldr_s2))
            && write_guest_code(mem, s + 8, nop_w, sizeof(nop_w)))
            add_toggle(s + 8, nop_w, vsqrt_s2, sizeof(nop_w));
    }

    // Scripted Actor linear movement: scale per-frame speed by 0.5 at 60 fps (matching PS4 g_dt * 30.0f)
    const Address act_lin_a = find_one("8D EC 04 0B FB FF E2 45 8D ED 04 2B 14 F1 F4 00 8D ED 06 3B");
    const Address act_lin_b = find_one("E0 F9 8F 6C 01 F9 0F 0A 02 F9 0F 2A 04 FF F4 0D 26 EF B6 21 14 F1 30 00");
    if (act_lin_a && act_lin_b == act_lin_a + 56) {
        constexpr uint16_t vstm_d0_d2[] = { 0xEC8D, 0x0B06 }; // vstmia sp,{d0-d2} (frees the vstr d2,[sp,#16] slot)
        constexpr uint16_t scale_1[] = { 0xEFC7, 0x8F10 }; // vmov.f32 d24,#1.0
        constexpr uint16_t scale_half[] = { 0xEFC6, 0x8F10 }; // vmov.f32 d24,#0.5
        constexpr uint16_t vmul_d2[] = { 0xFF06, 0x2DB8 }; // vmul.f32 d2,d22,d24
        if (write_guest_code(mem, act_lin_a, vstm_d0_d2, sizeof(vstm_d0_d2))
            && write_guest_code(mem, act_lin_a + 8, scale_1, sizeof(scale_1))
            && write_guest_code(mem, act_lin_b + 16, vmul_d2, sizeof(vmul_d2)))
            add_toggle(act_lin_a + 8, scale_1, scale_half, sizeof(scale_1));
    }

    // Scripted Actor steered lerp movement: ScaleLerpFactor([actor+0xf8]) = 1 - sqrt(1 - t) and pos += vel * 0.5 at 60 fps
    if (const Address s = find_one(
            "94 ED 3E 0A D4 ED 70 0A B7 EE 00 1A 60 EE 80 0A 9D ED 1E 2B 31 EE 40 0A 9D ED 20 3B "
            "9D ED 10 1B BC FF 00 4C B4 FF 00 0C B4 FF 44 4C 4E FF 54 0D E2 FF 40 01")) {
        constexpr uint16_t lerp_code[] = {
            0xEE31, 0x0A40, // vsub.f32 s0,s2,s0    (1 - t)
            0xF3AF, 0x8000, // nop.w                (toggled to vsqrt.f32 s0,s0 at 60 fps)
            0xEE31, 0x1A40, // vsub.f32 s2,s2,s0    (t' = 1 - s0)
            0xEE60, 0x0A81, // vmul.f32 s1,s1,s2    (target_speed * t')
            0xED9D, 0x2B1E, // vldr d2,[sp,#120]
            0xED9D, 0x3B20, // vldr d3,[sp,#128]
            0xED9D, 0x1B10, // vldr d1,[sp,#64]
            0xFFBC, 0x4C40, // vdup.32 q2,d0[1]
        };
        constexpr uint16_t nop_w[] = { 0xF3AF, 0x8000 };
        constexpr uint16_t vsqrt_s0[] = { 0xEEB1, 0x0AC0 }; // vsqrt.f32 s0,s0
        if (write_guest_code(mem, s + 12, lerp_code, sizeof(lerp_code)))
            add_toggle(s + 16, nop_w, vsqrt_s0, sizeof(nop_w));
    }
    if (const Address s = find_one("9D ED 1A 0B 9D ED 1C 1B 9D ED 16 2B 9D ED 18 3B 9D ED 12 4B 9D ED 14 5B 0C EF 60 6D")) {
        constexpr uint16_t step_code[] = {
            0xA812, // add r0,sp,#72
            0xECB0, 0x4B04, // vldmia r0!,{d4-d5}
            0xECB0, 0x2B04, // vldmia r0!,{d2-d3}
            0xEC90, 0x0B04, // vldmia r0,{d0-d1}
            0xEF87, 0x6F50, // vmov.f32 q3,#1.0     (toggled to #0.5 at 60 fps)
            0xFF00, 0x6DD6, // vmul.f32 q3,q8,q3
            0xEF0C, 0x6D46, // vadd.f32 q3,q6,q3
            0xBF00, // nop
        };
        constexpr uint16_t q3_1[] = { 0xEF87, 0x6F50 }; // vmov.f32 q3,#1.0
        constexpr uint16_t q3_half[] = { 0xEF86, 0x6F50 }; // vmov.f32 q3,#0.5
        if (write_guest_code(mem, s, step_code, sizeof(step_code)))
            add_toggle(s + 14, q3_1, q3_half, sizeof(q3_1));
    }

    // Per-frame dt-less player/world velocity damping & step constants (d -> sqrt(d), lerp -> 1 - sqrt(1 - t), step -> 0.5x)
    if (const Address s = find_one("4E F2 48 10 02 EF 44 ED C3 F6 7A 70 A6 EE 10 0B 04 FF 56 2D 02 F9 0F 2A"))
        add_float_toggle(s, s + 8, 0.98f, std::sqrt(0.98f));
    if (const Address s = find_one("20 F9 0F 0A 4E F2 48 12 C3 F6 7A 72 A2 EE 10 2B 00 FF 52 2D 00 F9 0F 2A"))
        add_float_toggle(s + 4, s + 8, 0.98f, std::sqrt(0.98f));
    if (const Address s = find_one("41 F2 7B 41 94 F8 04 28 C3 F6 6E 71 00 EE 10 1A 00 2A 05 D0 45 F2 EC 11 C3 F6 78 71 00 EE 10 1A")) {
        add_float_toggle(s, s + 8, 0.93f, std::sqrt(0.93f));
        add_float_toggle(s + 20, s + 24, 0.97f, std::sqrt(0.97f));
    }
    if (const Address s = find_one("60 68 45 F2 EC 13 40 F6 09 02 00 21 A1 54 C3 F6 78 73 43 61 60 68 41 63"))
        add_float_toggle(s + 2, s + 14, 0.97f, std::sqrt(0.97f));
    if (const Address s = find_one("64 EF 52 ED 41 F2 7B 41 46 EF F8 CD C3 F6 6E 71 40 F6 8C 02 6A EF D0 CD"))
        add_float_toggle(s + 4, s + 12, 0.93f, std::sqrt(0.93f));
    if (const Address s = find_one("43 F2 33 30 07 F9 0F 2A 21 F9 0F 0A C3 F6 73 70 A2 EE 10 0B"))
        add_float_toggle(s, s + 12, 0.95f, std::sqrt(0.95f));
    if (const Address s = find_one("4C F6 CD 41 42 F6 04 20 C3 F6 CC 51 00 EE 90 1A 20 18 90 ED 00 0A"))
        add_float_toggle(s, s + 8, 0.1f, 0.05f);
    if (const Address s = find_one("10 F1 08 01 21 F9 0F 0A 43 F2 33 32 C3 F6 73 72 A2 EE 10 2B 14 F5 D8 71"))
        add_float_toggle(s + 8, s + 12, 0.95f, std::sqrt(0.95f));
    if (const Address s = find_one("10 F5 9C 71 21 F9 0F 0A 43 F2 33 31 C3 F6 73 71 A2 EE 10 1B 00 FF 52 0D 10 F5 9C 71"))
        add_float_toggle(s + 8, s + 12, 0.95f, std::sqrt(0.95f));
    if (const Address s = find_one("48 F2 1F 50 14 F1 70 01 C3 F6 6B 70 A2 EE 10 0B 11 F5 00 51 21 F9 0F 0A"))
        add_float_toggle(s, s + 8, 0.92f, std::sqrt(0.92f));
    if (const Address s = find_one("14 F5 66 73 49 F6 9A 10 C3 F6 79 70 B4 EE 60 0A 04 F5 66 7E"))
        add_float_toggle(s + 4, s + 8, 0.975f, std::sqrt(0.975f));
    if (const Address s = find_one("14 F5 5A 70 20 F9 0F 0A 43 F2 33 30 C3 F6 73 70 A2 EE 10 0B 43 F2 33 31 00 FF 52 0D C3 F6 73 71")) {
        add_float_toggle(s + 8, s + 12, 0.95f, std::sqrt(0.95f));
        add_float_toggle(s + 20, s + 28, 0.95f, std::sqrt(0.95f));
    }
    // Kitten::UpdateMove timed damping (0.85f) and Kitten body/lean damping (0.875, 0.9, 0.94 x2, 0.07)
    if (const Address s = find_one("49 F6 9A 10 27 F9 0F 0A C3 F6 59 70 A2 EE 10 0B 48 F2 88 20"))
        add_float_toggle(s, s + 8, 0.85f, std::sqrt(0.85f));
    if (const Address s = find_one("B6 EE 0C 0A 73 EE 61 0A C4 ED 01 1A 20 EE 80 0A 84 ED 02 0A")) {
        constexpr uint16_t damp_09375[] = { 0xEEB6, 0x0A0E }; // vmov.f32 s0,#0.9375 (~sqrt(0.875))
        add_toggle(s, Ptr<const uint8_t>(s).get(mem), damp_09375, sizeof(damp_09375));
    }
    if (const Address s = find_one("46 F2 66 60 33 EE 61 0A C3 F6 66 70 00 EE 90 0A C4 ED 04 1A 20 EE 20 0A"))
        add_float_toggle(s, s + 8, 0.9f, std::sqrt(0.9f));
    if (const Address s = find_one("4A F2 D7 31 C3 F6 70 71 03 EE 10 1A 29 EE 01 1A F1 EE 49 1A 21 EE 28 2A"))
        add_float_toggle(s, s + 4, 0.94f, std::sqrt(0.94f));
    if (const Address s = find_one("4A F2 D7 31 F0 EE 60 2A 61 EE 08 0A C3 F6 70 71 02 EE 10 1A 40 F2 9C 61"))
        add_float_toggle(s, s + 12, 0.94f, std::sqrt(0.94f));
    if (const Address s = find_one("90 ED 00 0A 45 F6 29 40 C3 F6 8F 50 00 EE 90 0A 40 F6 DB 70 C4 F2 C9 00"))
        add_float_toggle(s + 4, s + 8, 0.07f, 0.035f);
    // PlayerActionRun (0.4, -0.5, -1.3, 1.5, 0.8), PlayerActionJump (8-frame counter), PlayerActionDmgKnockback (0.8), Land (0.99)
    if (const Address s = find_one("4C F6 CD 42 C3 F6 CC 62 A2 EE 10 2B 0A F1 D8 03 23 F9 0F 0A 0A F1 D8 02"))
        add_float_toggle(s, s + 4, 0.4f, std::sqrt(0.4f));
    if (const Address s = find_one("B8 EE 08 0A 02 D0 BE F1 02 0F 1E D1 B6 EE 00 1A 70 EE C1 0A")) {
        constexpr uint16_t step_025[] = { 0xEEB5, 0x1A00 }; // vmov.f32 s2,#0.25
        add_toggle(s + 12, Ptr<const uint8_t>(s + 12).get(mem), step_025, sizeof(step_025));
    }
    if (const Address s = find_one("46 F2 66 62 C3 F6 A6 72 01 EE 10 2A 70 EE C1 0A F4 EE 40 0A"))
        add_float_toggle(s, s + 4, 1.3f, 0.65f);
    if (const Address s = find_one("B0 EE 40 2A B0 EE 41 0A B7 EE 08 1A F9 EE 04 1A 02 EE 01 0A B4 EE 61 0A")) {
        constexpr uint16_t step_075[] = { 0xEEB6, 0x1A08 }; // vmov.f32 s2,#0.75
        add_toggle(s + 8, Ptr<const uint8_t>(s + 8).get(mem), step_075, sizeof(step_075));
    }
    if (const Address s = find_one("21 F9 0F EA 4C F6 CD 41 C3 F6 4C 71 A0 EE 10 1B 09 F1 38 01 09 F1 D8 02"))
        add_float_toggle(s + 4, s + 8, 0.8f, std::sqrt(0.8f));
    if (const Address s = find_one("08 6B 01 38 08 63 61 68 0A 6B 00 2A 00 F3 63 81 08 20 08 63 D4 F8 C4 31")) {
        constexpr uint16_t cnt_16 = 0x2010; // movs r0,#16
        add_toggle(s + 16, Ptr<const uint8_t>(s + 16).get(mem), &cnt_16, sizeof(cnt_16));
    }
    if (const Address s = find_one("14 F5 D8 70 4C F6 CD 42 02 EF 50 4D C3 F6 4C 72 A0 EE 10 2B 00 F9 0F 4A"))
        add_float_toggle(s + 4, s + 12, 0.8f, std::sqrt(0.8f));
    if (const Address s = find_one("20 F9 0F 2A 47 F2 A4 02 C3 F6 7D 72 A4 EE 10 2B 02 EF 40 2D 00 FF 54 0D"))
        add_float_toggle(s + 4, s + 8, 0.99f, std::sqrt(0.99f));
    // PlayerActionSlide damping & lerp constants (0.95, 0.2 ramp, 0.8, 0.86, 0.8, 0.95, 0.1 lerp, 0.9)
    if (const Address s = find_one("43 F2 33 31 B0 EF 40 08 2A EF F2 6D C3 F6 73 71 2C EF C0 0D 27 EF 17 31"))
        add_float_toggle(s, s + 12, 0.95f, std::sqrt(0.95f));
    if (const Address s = find_one("20 F9 0F 6A 4C F6 CD 41 C3 F6 4C 61 00 FF 52 0D A0 FF 44 61 00 F9 0F 6A"))
        add_float_toggle(s + 4, s + 8, 0.2f, 0.1f);
    if (const Address s = find_one("4C F6 CD 41 C3 F6 4C 71 A2 EE 10 1B 10 F1 20 02 22 F9 0F 0A 20 30 00 FF"))
        add_float_toggle(s, s + 4, 0.8f, std::sqrt(0.8f));
    if (const Address s = find_one("22 F9 0F 0A 42 F6 F6 00 C3 F6 5C 70 A2 EE 10 0B 00 FF 52 0D 20 1C 29 1C"))
        add_float_toggle(s + 4, s + 8, 0.86f, std::sqrt(0.86f));
    if (const Address s = find_one("80 F0 5F 82 4C F6 CD 41 20 F9 0F 0A C3 F6 4C 71 A2 EE 10 1B 01 25 00 26"))
        add_float_toggle(s + 4, s + 12, 0.8f, std::sqrt(0.8f));
    if (const Address s = find_one("60 68 43 F2 33 31 20 F9 0F 0A C3 F6 73 71 A2 EE 10 1B 00 FF 52 0D 00 F9"))
        add_float_toggle(s + 2, s + 10, 0.95f, std::sqrt(0.95f));
    if (const Address s = find_one(
            "4C F6 CD 41 C3 F6 CC 51 A4 EE 10 1B 20 EF 42 6D 10 F1 20 01 61 F9 0F 0A 15 F1 38 01 "
            "11 F5 00 61 61 F9 0F 2A 06 EF 54 2D 46 F2 66 63 00 EF 60 0D C3 F6 66 73 A4 EE 10 3B")) {
        add_float_toggle(s, s + 4, 0.1f, 1.f - std::sqrt(0.9f));
        add_float_toggle(s + 40, s + 48, 0.9f, std::sqrt(0.9f));
    }

    gravity_rush = { .dt = dt, .flag = flag, .fast = false, .toggles = std::move(toggles) };
    LOG_INFO("{}: Gravity Rush 60 fps with the vblank above 60 Hz (guest code fix at 0x{:08X}, {} dt sites, {} toggle patches)",
        module.module_name, hook, patched, gravity_rush.toggles.size());
}

constexpr auto TICK_60HZ = std::chrono::microseconds(16683);

// Ratchet & Clank 1 to 3 run 60 ticks a second and hide every second one, so a faster vblank also ran the games twice as
// fast. The end of a tick asks three times whether the next one is hidden: an even tick before it shows its picture, every
// tick that shows one, and an odd tick after it.
struct {
    Address hide = 0; // the flag of the game, off while it plays its videos
    Address decides = 0; // the second question, the answer holds until it comes again
    bool hidden = true;
    bool even = false;
    std::chrono::steady_clock::time_point due;
} ratchet;

void find_ratchet_ticks(EmuEnvState &emuenv, const SceKernelModuleInfo &module) {
    MemState &mem = emuenv.mem;
    const std::vector<Address> sites = find_code(mem, module, parse_bytes("70 69 10 F0 01 00 04 D1 ?? ?? ?? ?? 00 28 40 F0 ?? 80")); // ldr r0,[r6,#0x14]; ands.w r0,r0,#1; bne odd; bl hidden; cmp r0,#0; bne.w end
    if (sites.size() != 1)
        return;
    const Address hidden = call_target(mem, sites.front() + 8); // movw r0,flag; movt r0,flag; ldrb r0,[r0]; bx lr
    constexpr uint16_t end[] = { 0x7800, 0x4770 };
    if (!is_valid_addr_range_size(mem, hidden, 12) || std::memcmp(Ptr<const uint8_t>(hidden + 8).get(mem), end, sizeof(end)) != 0)
        return;
    // The fixes for the Ratchet & Clank Collection, a plugin, have a hook in place of the first two
    if (!is_mov(mem, hidden, 0xF240, 0) || !is_mov(mem, hidden + 4, 0xF2C0, 0))
        return;
    const Address flag = mov_value(mem, hidden, hidden + 4);
    const Address stub = create_hle_stub(mem, 0x795231B8, "ratchetHideNextTick");
    const auto jump = branch_code(stub, false);
    if (!stub || !write_guest_code(mem, hidden, jump.data(), sizeof(jump)))
        return;
    ratchet = { .hide = flag, .decides = sites.front() + 22 };
    LOG_INFO("{}: 60 fps with the vblank above 60 Hz (guest code fix at 0x{:08X})", module.module_name, hidden);
}

// The time up to which Jak and Daxter 1 has counted its ticks
std::chrono::steady_clock::time_point jak_counted;

// Jak and Daxter 1 waits for 3 vblanks a frame and counts 3 ticks of 1/60 s for each, so a faster vblank also ran the game
// faster. It can count the ticks that went by. The result of the division that did so on the PS2 is not used any more.
bool find_jak_ticks(EmuEnvState &emuenv, const SceKernelModuleInfo &module) {
    MemState &mem = emuenv.mem;
    const std::vector<Address> sites = find_code(mem, module, parse_bytes("38 6B 39 6C 09 B1 ?? ?? ?? ?? C1 17 02 1C 0B 1C 57 F8 F0 2C")); // ldr r0,[r7,#0x30]; ldr r1,[r7,#0x40]; cbz r1,+4; bl divide; asrs r1,r0,#31; adds r2,r0,#0; adds r3,r1,#0; ldr.w r2,[r7,#-0xf0]
    const Address stub = sites.size() == 1 ? create_hle_stub(mem, 0xD765AAC8, "jakFrameTicks") : 0;
    const auto call = branch_code(stub, true);
    const uint16_t code[] = { 0xF857, 0x0CF0, call[0], call[1], call[2], call[3], call[4], 0x1C02, 0xF3AF, 0x8000 }; // ldr.w r0,[r7,#-0xf0]; the call; adds r2,r0,#0; nop.w
    return stub && write_guest_code(mem, sites.front(), code, sizeof(code));
}

// Dead Nation paces its display callback with sceDisplayWaitVblankStartMulti(2), so a 120 Hz vblank alone runs
// the game at 60 fps and double speed. Its TimingConfig stores { update_fps, update_dt, render_fps, render_dt }
// initialized to 30 fps in Game's constructor, and gameplay also clamps real_dt up to 1/30 and passes a fixed
// 1/30 to a worker job. A per-frame hook in MainFrameTick updates TimingConfig and toggles those constants
// between 30 fps and 60 fps following active_vblank_rate.
struct {
    Address tc_ptr = 0; // global pointer to TimingConfig
    Address flag = 0; // byte checked in MainFrameTick before stepping the simulation
    bool fast = false;
    std::vector<TogglePatch> toggles;
} dead_nation;

void find_dead_nation_frame_rate(EmuEnvState &emuenv, const SceKernelModuleInfo &module) {
    dead_nation = {};
    MemState &mem = emuenv.mem;
    const auto find_one = [&](std::string_view pattern) {
        const std::vector<Address> sites = find_code(mem, module, parse_bytes(pattern));
        return sites.size() == 1 ? sites.front() : 0;
    };
    const auto add_movt_toggle = [&](std::vector<TogglePatch> &toggles, Address at, uint32_t expected_slow, uint32_t fast_val) {
        const uint32_t reg = mov_reg(mem, at);
        if (!is_mov(mem, at, 0xF2C0, reg) || mov_immediate(mem, at) != expected_slow)
            return;
        const auto slow = thumb_mov(0xF2C0, reg, expected_slow);
        const auto fast = thumb_mov(0xF2C0, reg, fast_val);
        TogglePatch patch{ .at = at, .size = sizeof(slow) };
        std::memcpy(patch.slow.data(), slow.data(), sizeof(slow));
        std::memcpy(patch.fast.data(), fast.data(), sizeof(fast));
        toggles.push_back(patch);
    };

    // MainFrameTick: movw/movt r0,flag; ldrb r0,[r0]; cbnz; vldr s0,[r4,#16]; ldr r0,[r4,#4]; vmov s3,#8.0; vldr s1,[r0,#8]; vldr s4,[r0,#16]
    const Address hook = find_one(
        "?? ?? ?? ?? ?? ?? ?? ?? 00 78 ?? B9 94 ED 04 0A 60 68 F2 EE 00 1A D0 ED 02 0A 90 ED 04 2A E0 68 60 EE A1 1A B0 EE 42 1A");
    // Game ctor: movw r0,tc_ptr; movs r6,#0; strb.w r6,[r5,#0x125]; movt r0,tc_ptr; ldr r0,[r0]; vmov s0,#30.0; ldr r1,[r0]; ldr r1,[r1,#12]; blx r1
    const Address ctor = find_one(
        "?? ?? ?? ?? 00 26 85 F8 25 61 ?? ?? ?? ?? 00 68 B3 EE 0E 0A 01 68 C9 68 88 47");
    if (!hook || !ctor
        || !is_mov(mem, hook, 0xF240, 0) || !is_mov(mem, hook + 4, 0xF2C0, 0)
        || !is_mov(mem, ctor, 0xF240, 0) || !is_mov(mem, ctor + 10, 0xF2C0, 0))
        return;

    const Address flag = mov_value(mem, hook, hook + 4);
    const Address tc_ptr = mov_value(mem, ctor, ctor + 10);
    if (!is_valid_addr_range_size(mem, flag, 1) || !is_valid_addr_range_size(mem, tc_ptr, sizeof(Address)))
        return;

    const Address stub = create_hle_stub(mem, 0xD41E7A53, "deadNationSyncRate");
    const auto call = branch_code(stub, true);
    if (!stub || !write_guest_code(mem, hook, call.data(), sizeof(call)))
        return;

    std::vector<TogglePatch> toggles;
    // Gameplay real_dt minimum clamp: 1/30 (0x3D088889) -> 1/60 (0x3C888889)
    if (const Address s = find_one("48 F6 89 00 C3 F6 08 50 00 EE 90 0A 4C F6 CE 40 C3 F6 4C 50 01 EE 10 0A 00 21 B4 EE 60 0A F1 EE 10 FA B8 BF B0 EE 60 0A"))
        add_movt_toggle(toggles, s + 4, 0x3D08u, 0x3C88u);
    // Gameplay worker ring-buffer job: fixed 1/30 -> 1/60
    if (const Address s = find_one("48 F6 89 0E C3 F6 08 5E 00 EE 10 EA DB F8 7C E0 52 46 03 96 43 46 CD F8 14 E0"))
        add_movt_toggle(toggles, s + 4, 0x3D08u, 0x3C88u);
    // FPS display clamp: 29.97f (0x41EFC28F) -> 59.94f (0x426FC28F)
    if (const Address s = find_one("F5 EE 00 0A 4C F2 8F 22 30 EE 01 0A C4 F2 EF 12 01 EE 10 2A 30 EE 21 0A 01 31 01 60 20 EE 20 0A"))
        add_movt_toggle(toggles, s + 12, 0x41EFu, 0x426Fu);

    dead_nation = { .tc_ptr = tc_ptr, .flag = flag, .fast = false, .toggles = std::move(toggles) };
    LOG_INFO("{}: Dead Nation 60 fps with the vblank above 60 Hz (guest code fix at 0x{:08X}, {} toggle patches)",
        module.module_name, hook, dead_nation.toggles.size());
}

// Senran Kagura: Estival Versus already scales gameplay, combat, animations and shaders from real frame time
// (delta_60hz = delta_us * 1e-6 * 60), but caps itself to 30 fps via a process-time busy-wait in Present that
// reads g_frame_mode (1 -> 60 / (1 + 1) = 30 fps). Its display callback also waits for g_frame_mode + 1 = 2
// vblanks, which is already 60 fps at a 120 Hz vblank. Returning 0 (60 fps cap) to Present's limiter when
// active_vblank_rate > 60 unlocks 60 fps at 1x speed while keeping 30 fps when <= 60 Hz.
struct {
    Address mode = 0; // global uint32_t frame divider (0 = 60 fps, 1 = 30 fps, 4 = uncapped)
    bool fast = false;
} senran_kagura;

void find_senran_kagura_frame_rate(EmuEnvState &emuenv, const SceKernelModuleInfo &module) {
    senran_kagura = {};
    MemState &mem = emuenv.mem;
    const std::vector<Address> sites = find_code(mem, module, parse_bytes(
        "?? ?? ?? ?? ?? ?? ?? ?? 04 68 04 2C ?? D0 60 1C 00 EE 10 0A 00 20 C4 F2 70 20 08 EE 10 0A "
        "?? ?? ?? ?? B8 EE C0 0A ?? ?? ?? ?? 04 68 88 EE 00 8A"));
    if (sites.size() != 1)
        return;
    const Address site = sites.front();
    if (!is_mov(mem, site, 0xF240, 0) || !is_mov(mem, site + 4, 0xF2C0, 0))
        return;
    const Address mode = mov_value(mem, site, site + 4);
    if (!is_valid_addr_range_size(mem, mode, sizeof(uint32_t)))
        return;

    const Address stub = create_hle_stub(mem, 0x5E7A9C31, "senranKaguraPresentMode");
    const auto call = branch_code(stub, true);
    const uint16_t beq_inst = *Ptr<const uint16_t>(site + 12).get(mem);
    // Replace movw/movt r0,mode; ldr r4,[r0]; cmp r4,#4; beq skip; adds r0,r4,#1
    // with    call stub (-> r0); cmp r0,#4; beq skip; adds r0,#1
    const uint16_t patch[] = { call[0], call[1], call[2], call[3], call[4], 0x2804, beq_inst, 0x3001 };
    if (!stub || !write_guest_code(mem, site, patch, sizeof(patch)))
        return;

    senran_kagura = { .mode = mode, .fast = false };
    LOG_INFO("{}: Senran Kagura: Estival Versus 60 fps with the vblank above 60 Hz (guest code fix at 0x{:08X})",
        module.module_name, site);
}

// Senran Kagura: Shinovi Versus measures real frame time in its main loop (delta = delta_us * 1e-6 * g_base_fps,
// where g_base_fps is 30.0 in gameplay and 60.0 in 60 fps menus, except during a fixed-step cutscene that clears
// g_use_real_dt to 0). In 30 fps gameplay (g_frame_mode == 1), Present busy-waits on g_fps_table[g_frame_mode]
// ({ 60, 30, 20, 15, 60 }) while the display callback waits g_frame_mode + 1 vblanks. At a vblank above 60 Hz
// (while g_use_real_dt != 0), we raise g_fps_table[1] from 30 to 60 once per frame in the main loop, pace the
// display callback to 60 fps (or 30 fps during the fixed-step cutscene) so neither menus nor cutscenes busy-wait,
// return 0 from GetFrameMode() so its two 0.5x animation-step callers halve their step, and double the two
// integer-clamped frame timers that truncate delta < 1.0 to 1.
struct {
    Address use_real_dt = 0; // global uint8_t flag (1 = real delta time, 0 = fixed 1.0 step)
    Address mode = 0; // global uint32_t frame divider (0 = 60 fps, 1 = 30 fps, 4 = uncapped)
    Address fps_table = 0; // global uint32_t[5] Present limiter table { 60, 30, 20, 15, 60 }
    std::atomic<bool> fast{ false };
    bool logged_fast = false;
    std::vector<TogglePatch> toggles;
} senran_kagura_sv;

void find_senran_kagura_sv_frame_rate(EmuEnvState &emuenv, const SceKernelModuleInfo &module) {
    senran_kagura_sv.use_real_dt = 0;
    senran_kagura_sv.mode = 0;
    senran_kagura_sv.fps_table = 0;
    senran_kagura_sv.fast.store(false, std::memory_order_relaxed);
    senran_kagura_sv.logged_fast = false;
    senran_kagura_sv.toggles.clear();

    MemState &mem = emuenv.mem;
    const auto find_one = [&](std::string_view pattern) {
        const std::vector<Address> sites = find_code(mem, module, parse_bytes(pattern));
        return sites.size() == 1 ? sites.front() : 0;
    };

    // Main loop real-dt check: movw/movt r1,&use_real_dt; ldrb r0,[r1]; cbz r0,...; bl GetBaseFps; ...; delta_us * 1e-6f
    const Address main_dt = find_one(
        "?? ?? ?? ?? ?? ?? ?? ?? 08 78 ?? B1 ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? D0 E9 04 01 00 EE 90 0A "
        "43 F2 BD 70 C3 F2 86 50 01 EE 10 0A F8 EE 60 0A");
    // Present busy-wait: subs r1,r0,r4; vmov s0,r1; movw r1,lo(mode); movw r2,lo(tbl); movt r1,hi(mode); ldr r1,[r1];
    // movs.w r3,#0x2400; vcvt.f32.u32 s0,s0; movt r2,hi(tbl); ldr.w r1,[r2,r1,lsl#2]; movt r3,#0x4974
    const Address present = find_one(
        "01 1B 00 EE 10 1A ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 09 68 5F F4 10 53 B8 EE 40 0A ?? ?? ?? ?? "
        "52 F8 21 10 C4 F6 74 13");
    // Display callback: push {r4-r6,lr}; sub sp,#32; ...; movw/movt r0,&mode; ldr r0,[r0]; movs r5,#0; adds r4,r5,#0;
    // cmp r0,#4; beq skip; movs r5,#1; adds r0,#1
    const Address disp_cb = find_one(
        "70 B5 88 B0 06 1C 00 A8 01 A9 ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 00 68 00 25 2C 1C 04 28 03 D0 01 25 01 30");
    if (!main_dt || !present || !disp_cb)
        return;

    const Address disp_hook = disp_cb + 14;
    if (!is_mov(mem, main_dt, 0xF240, 1) || !is_mov(mem, main_dt + 4, 0xF2C0, 1)
        || !is_mov(mem, present + 6, 0xF240, 1) || !is_mov(mem, present + 14, 0xF2C0, 1)
        || !is_mov(mem, present + 10, 0xF240, 2) || !is_mov(mem, present + 28, 0xF2C0, 2)
        || !is_mov(mem, disp_hook, 0xF240, 0) || !is_mov(mem, disp_hook + 4, 0xF2C0, 0))
        return;

    const Address use_real_dt = mov_value(mem, main_dt, main_dt + 4);
    const Address mode = mov_value(mem, present + 6, present + 14);
    const Address fps_table = mov_value(mem, present + 10, present + 28);
    if (mov_value(mem, disp_hook, disp_hook + 4) != mode
        || !is_valid_addr_range_size(mem, use_real_dt, 1)
        || !is_valid_addr_range_size(mem, mode, sizeof(uint32_t))
        || !is_valid_addr_range_size(mem, fps_table, 5 * sizeof(uint32_t))
        || *Ptr<const uint32_t>(fps_table).get(mem) != 60u
        || *Ptr<const uint32_t>(fps_table + 4).get(mem) != 30u)
        return;

    // Locate GetFrameMode(): movw r0,lo(mode); movt r0,hi(mode); ldr r0,[r0]; bx lr
    Address get_mode = 0;
    for (const Address site : find_code(mem, module, parse_bytes("?? ?? ?? ?? ?? ?? ?? ?? 00 68 70 47"))) {
        if (is_mov(mem, site, 0xF240, 0) && is_mov(mem, site + 4, 0xF2C0, 0)
            && mov_value(mem, site, site + 4) == mode) {
            if (get_mode) {
                get_mode = 0;
                break;
            }
            get_mode = site;
        }
    }
    if (!get_mode)
        return;

    const Address sync_stub = create_hle_stub(mem, 0x5E7A9C32, "senranKaguraSvSyncRate");
    const Address disp_stub = create_hle_stub(mem, 0x5E7A9C33, "senranKaguraSvDisplayMode");
    const Address get_mode_stub = create_hle_stub(mem, 0x5E7A9C34, "senranKaguraSvGetMode");
    if (!sync_stub || !disp_stub || !get_mode_stub)
        return;

    const auto sync_call = branch_code(sync_stub, true);
    const auto disp_call = branch_code(disp_stub, true);
    const auto get_mode_jump = branch_code(get_mode_stub, false);
    if (!write_guest_code(mem, main_dt, sync_call.data(), sizeof(sync_call))
        || !write_guest_code(mem, disp_hook, disp_call.data(), sizeof(disp_call))
        || !write_guest_code(mem, get_mode, get_mode_jump.data(), sizeof(get_mode_jump)))
        return;

    std::vector<TogglePatch> toggles;
    // Combat recovery timer: max(1, (int)GetScaledDelta()) counted up to 60 -> 120
    if (const Address s = find_one("?? ?? ?? ?? BD EE C0 0A D4 F8 E0 11 10 EE 10 0A 00 28 00 DC 01 20 08 18 C4 F8 E0 01 3C 28")) {
        TogglePatch p{ .at = s + 28, .size = 2 };
        constexpr uint16_t slow = 0x283Cu; // cmp r0, #60
        constexpr uint16_t fast = 0x2878u; // cmp r0, #120
        std::memcpy(p.slow.data(), &slow, sizeof(slow));
        std::memcpy(p.fast.data(), &fast, sizeof(fast));
        toggles.push_back(p);
    }
    // Idle timer: max(1, (int)GetScaledDelta()) counted up to 1350 -> 2700
    if (const Address s = find_one(
            "?? ?? ?? ?? BD EE C0 0A ?? ?? ?? ?? ?? ?? ?? ?? 08 68 10 EE 10 2A 49 68 00 2A 00 DC 01 22 "
            "?? ?? ?? ?? 89 18 ?? ?? ?? ?? 59 60 40 F2 46 52 91 42")) {
        TogglePatch p{ .at = s + 42, .size = 4 };
        const auto slow = thumb_mov(0xF240, 2, 1350u);
        const auto fast = thumb_mov(0xF240, 2, 2700u);
        std::memcpy(p.slow.data(), slow.data(), sizeof(slow));
        std::memcpy(p.fast.data(), fast.data(), sizeof(fast));
        toggles.push_back(p);
    }

    senran_kagura_sv.use_real_dt = use_real_dt;
    senran_kagura_sv.mode = mode;
    senran_kagura_sv.fps_table = fps_table;
    senran_kagura_sv.toggles = std::move(toggles);
    LOG_INFO("{}: Senran Kagura: Shinovi Versus 60 fps with the vblank above 60 Hz (guest code fix at 0x{:08X}, 0x{:08X}, 0x{:08X}, {} toggle patches)",
        module.module_name, main_dt, disp_hook, get_mode, senran_kagura_sv.toggles.size());
}

// Uppers runs at 30 fps (sceDisplayWaitVblankStartMulti(2)) with its combat, movement, camera, effects and
// animation speed driven through a global speed multiplier (1.0f normally, < 1.0f in slow-motion) plus a small
// set of per-frame 1/30 and vblank-interval consumers. At a vblank above 60 Hz, we pace the display callback to
// 60 fps, return half the speed multiplier from its getter (leaving the global itself at 1.0f so slow-mo writes
// and direct < 1.0f checks stay intact), halve skeletal animation steps in vfunc[+88] (skipping the getter's
// halving for its sole caller into vfunc[+88]), and toggle the remaining 30 Hz constants and < 1.0f getter checks.
struct {
    Address interval = 0; // global uint32_t vblank interval (2 in gameplay, 1 in menus)
    Address speed = 0; // global float speed multiplier (1.0f normal, < 1.0f slow-mo)
    Address char_tick_v88_ret = 0; // return address of the sole get_speed() call feeding vfunc[+88]
    std::atomic<bool> fast{ false };
    std::vector<TogglePatch> toggles;
} uppers;

void find_uppers_frame_rate(EmuEnvState &emuenv, const SceKernelModuleInfo &module) {
    uppers.interval = 0;
    uppers.speed = 0;
    uppers.char_tick_v88_ret = 0;
    uppers.fast.store(false, std::memory_order_relaxed);
    uppers.toggles.clear();

    MemState &mem = emuenv.mem;
    const auto find_one = [&](std::string_view pattern) {
        const std::vector<Address> sites = find_code(mem, module, parse_bytes(pattern));
        return sites.size() == 1 ? sites.front() : 0;
    };
    const auto add_toggle = [&](std::vector<TogglePatch> &toggles, Address at, const void *slow_bytes, const void *fast_bytes, uint8_t size) {
        TogglePatch patch{ .at = at, .size = size };
        std::memcpy(patch.slow.data(), slow_bytes, size);
        std::memcpy(patch.fast.data(), fast_bytes, size);
        toggles.push_back(patch);
    };
    const auto add_movt_toggle = [&](std::vector<TogglePatch> &toggles, Address at, uint32_t expected_slow, uint32_t fast_val) {
        const uint32_t reg = mov_reg(mem, at);
        if (!is_mov(mem, at, 0xF2C0, reg) || mov_immediate(mem, at) != expected_slow)
            return;
        const auto slow = thumb_mov(0xF2C0, reg, expected_slow);
        const auto fast = thumb_mov(0xF2C0, reg, fast_val);
        add_toggle(toggles, at, slow.data(), fast.data(), sizeof(slow));
    };

    // Display callback: strd r2,r3,[sp,#16]; adds r0,r1,#0; movs r1,#1; blx SetFrameBuf; movw/movt r0,interval; ldr r0,[r0]; blx WaitVblankStartMulti
    const Address disp_cb = find_one(
        "5F F4 70 72 5F F4 08 73 CD E9 04 23 08 1C 01 21 ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 00 68 ?? ?? ?? ??");
    // Fighter tick calling get_speed() and passing s0 into vfunc[+88]
    const Address char_v88 = find_one(
        "?? ?? ?? ?? 21 68 20 1C 89 6D 88 47 20 1C ?? ?? ?? ?? 21 68 20 1C D1 F8 8C 10 88 47");
    // Model animation vfunc[+88] wrapper (20 bytes)
    const Address anim_v88 = find_one(
        "10 B5 01 68 F0 EE 40 0A B7 EE 00 0A CA 6D 01 1C 90 47 10 BD");
    if (!disp_cb || !char_v88 || !anim_v88)
        return;

    const Address disp_hook = disp_cb + 20;
    const Address get_speed = call_target(mem, char_v88);
    constexpr uint16_t get_speed_tail[] = { 0xED90, 0x0A00, 0x4770 }; // vldr s0,[r0]; bx lr
    if (!is_mov(mem, disp_hook, 0xF240, 0) || !is_mov(mem, disp_hook + 4, 0xF2C0, 0)
        || !is_valid_addr_range_size(mem, get_speed, 14)
        || !is_mov(mem, get_speed, 0xF240, 0) || !is_mov(mem, get_speed + 4, 0xF2C0, 0)
        || std::memcmp(Ptr<const uint8_t>(get_speed + 8).get(mem), get_speed_tail, sizeof(get_speed_tail)) != 0)
        return;

    const Address interval = mov_value(mem, disp_hook, disp_hook + 4);
    const Address speed = mov_value(mem, get_speed, get_speed + 4);
    if (!is_valid_addr_range_size(mem, interval, sizeof(uint32_t)) || !is_valid_addr_range_size(mem, speed, sizeof(float)))
        return;

    const Address sync_stub = create_hle_stub(mem, 0x91B4C6D2, "uppersSyncRate");
    const Address speed_stub = create_hle_stub(mem, 0x91B4C6D3, "uppersGetSpeed");
    if (!sync_stub || !speed_stub)
        return;
    const auto sync_call = branch_code(sync_stub, true);
    const auto speed_jump = branch_code(speed_stub, false);
    if (!write_guest_code(mem, disp_hook, sync_call.data(), sizeof(sync_call))
        || !write_guest_code(mem, get_speed, speed_jump.data(), sizeof(speed_jump)))
        return;

    std::vector<TogglePatch> toggles;

    // Rewrite vfunc[+88] into a 20-byte tail call that scales s0 by s1 (1.0f at 30 fps, 0.5f at 60 fps) so runtime toggles flip a single 4-byte instruction
    constexpr uint16_t anim_v88_tail[] = {
        0x6801, // ldr r1,[r0,#0]
        0x6DCA, // ldr r2,[r1,#92]
        0x0001, // movs r1,r0
        0xEEF7, 0x0A00, // vmov.f32 s1,#1.0 (toggled to #0.5 at 60 fps)
        0xEE60, 0x0A20, // vmul.f32 s1,s0,s1
        0xEEB7, 0x0A00, // vmov.f32 s0,#1.0
        0x4710, // bx r2
    };
    constexpr uint16_t vmov_s1_1[] = { 0xEEF7, 0x0A00 };
    constexpr uint16_t vmov_s1_half[] = { 0xEEF6, 0x0A00 };
    if (write_guest_code(mem, anim_v88, anim_v88_tail, sizeof(anim_v88_tail)))
        add_toggle(toggles, anim_v88 + 6, vmov_s1_1, vmov_s1_half, sizeof(vmov_s1_1));

    // Character movement vertical speed: reuse s2 (already from get_speed()) instead of reading raw speed directly
    if (const Address s = find_one(
            "B0 EE 40 1A 9B ED 04 0A DB ED 05 0A DB ED 06 1A ?? ?? ?? ?? ?? ?? ?? ?? 20 EE 01 0A 60 EE 81 0A 21 EE 81 1A "
            "D0 ED 00 1A 8B ED 04 0A CB ED 05 0A 8B ED 06 1A 21 EE 88 8A")) {
        if (is_mov(mem, s + 16, 0xF240, 0) && is_mov(mem, s + 20, 0xF2C0, 0) && mov_value(mem, s + 16, s + 20) == speed) {
            constexpr uint16_t save_s2[] = { 0xEEB0, 0x2A41, 0xBF00, 0xBF00 }; // vmov.f32 s4,s2; nop; nop
            constexpr uint16_t load_s3[] = { 0xEEF0, 0x1A42 }; // vmov.f32 s3,s4
            write_guest_code(mem, s + 16, save_s2, sizeof(save_s2));
            write_guest_code(mem, s + 36, load_s3, sizeof(load_s3));
        }
    }

    // Callers of get_speed() that check "speed < 1.0f" to detect active slow-motion: toggle threshold 1.0f -> 0.5f
    constexpr uint16_t vcmp_s0_s1[] = { 0xEEB4, 0x0A60 };
    for (const SceKernelSegmentInfo &segment : module.segments) {
        if ((segment.perms & 1) == 0 || !segment.vaddr || segment.memsz < 16)
            continue;
        const Address seg_start = segment.vaddr.address();
        const Address seg_end = seg_start + segment.memsz - 14;
        const uint8_t *const code = segment.vaddr.cast<const uint8_t>().get(mem);
        for (Address addr = seg_start; addr <= seg_end; addr += 2) {
            const size_t off = addr - seg_start;
            uint16_t hw[2];
            std::memcpy(hw, code + off, sizeof(hw));
            if ((hw[0] & 0xF800) != 0xF000 || (hw[1] & 0xD000) != 0xD000)
                continue;
            if (call_target(mem, addr) != get_speed)
                continue;
            if (std::memcmp(code + off + 4, vmov_s1_1, sizeof(vmov_s1_1)) != 0)
                continue;
            if (std::memcmp(code + off + 8, vcmp_s0_s1, sizeof(vcmp_s0_s1)) == 0
                || std::memcmp(code + off + 10, vcmp_s0_s1, sizeof(vcmp_s0_s1)) == 0)
                add_toggle(toggles, addr + 4, vmov_s1_1, vmov_s1_half, sizeof(vmov_s1_1));
        }
    }

    // Vblank-interval consumers that expect 1 at 60 fps and 2 at 30 fps (shader tick counter, dt table, audio fade)
    const std::vector<Address> pres_cnt = find_code(mem, module, parse_bytes("01 68 ?? ?? ?? ?? 12 68 89 18 01 60 ?? ?? ?? ??"));
    if (pres_cnt.size() == 2) {
        constexpr uint16_t mov_r2_1 = 0x2201; // movs r2,#1
        for (Address s : pres_cnt) {
            if (is_mov(mem, s - 8, 0xF240, 2) && is_mov(mem, s + 2, 0xF2C0, 2) && mov_value(mem, s - 8, s + 2) == interval)
                add_toggle(toggles, s + 6, Ptr<const uint8_t>(s + 6).get(mem), &mov_r2_1, sizeof(mov_r2_1));
        }
    }
    if (const Address s = find_one("?? ?? ?? ?? ?? ?? ?? ?? 09 68 ?? ?? ?? ?? ?? ?? ?? ?? 89 00 8B 18 93 ED 00 0A")) {
        if (is_mov(mem, s, 0xF240, 1) && is_mov(mem, s + 4, 0xF2C0, 1) && mov_value(mem, s, s + 4) == interval) {
            constexpr uint16_t mov_r1_1 = 0x2101; // movs r1,#1
            add_toggle(toggles, s + 8, Ptr<const uint8_t>(s + 8).get(mem), &mov_r1_1, sizeof(mov_r1_1));
        }
    }
    if (const Address s = find_one("?? ?? ?? ?? 02 90 ?? ?? ?? ?? 0D 68 ?? ?? ?? ?? ?? ?? ?? ?? 86 19 C7 19 01 24")) {
        if (is_mov(mem, s, 0xF240, 1) && is_mov(mem, s + 6, 0xF2C0, 1) && mov_value(mem, s, s + 6) == interval) {
            constexpr uint16_t mov_r5_1 = 0x2501; // movs r5,#1
            add_toggle(toggles, s + 10, Ptr<const uint8_t>(s + 10).get(mem), &mov_r5_1, sizeof(mov_r5_1));
        }
    }

    // Direct arithmetic readers of raw speed global (scale their fixed multipliers by 0.5 at 60 fps)
    const std::vector<Address> anim_2x = find_code(mem, module, parse_bytes("C4 EF 10 16 10 6A C1 6D A1 F9 8F 2C 04 31 A1 F9 8F 1C"));
    if (anim_2x.size() == 2) {
        constexpr uint16_t d17_1[] = { 0xEFC7, 0x1F10 }; // vmov.f32 d17,#1.0
        for (Address s : anim_2x)
            add_toggle(toggles, s, Ptr<const uint8_t>(s).get(mem), d17_1, sizeof(d17_1));
    }
    const std::vector<Address> qtr_spd = find_code(mem, module, parse_bytes(
        "?? ?? ?? ?? F5 EE 00 0A ?? ?? ?? ?? 90 ED 00 1A 00 20 00 EE 10 0A ?? ?? 00 21 61 EE 20 0A"));
    if (qtr_spd.size() == 2) {
        constexpr uint16_t s1_eighth[] = { 0xEEF4, 0x0A00 }; // vmov.f32 s1,#0.125
        for (Address s : qtr_spd) {
            if (is_mov(mem, s, 0xF240, 0) && is_mov(mem, s + 8, 0xF2C0, 0) && mov_value(mem, s, s + 8) == speed)
                add_toggle(toggles, s + 4, Ptr<const uint8_t>(s + 4).get(mem), s1_eighth, sizeof(s1_eighth));
        }
    }
    if (const Address s = find_one("5F F4 03 70 62 EF B2 01 C3 F6 AB 60 81 EE 90 0B 63 EF B1 0D"))
        add_movt_toggle(toggles, s + 8, 0x3EABu, 0x3E2Bu); // 1/3 -> 1/6
    if (const Address s = find_one("4A F6 AB 26 ?? ?? ?? ?? C3 F6 AA 56 80 EE 90 6B"))
        add_movt_toggle(toggles, s + 8, 0x3DAAu, 0x3D2Au); // 1/12 -> 1/24
    if (const Address s = find_one("4C F6 CD 42 ?? ?? ?? ?? D1 ED 00 0A C3 F6 CC 52 01 EE 10 2A 01 28 05 D1 49 F6 9A 10 C3 F6 99 60 01 EE 10 0A")) {
        add_movt_toggle(toggles, s + 12, 0x3DCCu, 0x3D4Cu); // 0.1f -> 0.05f
        add_movt_toggle(toggles, s + 28, 0x3E99u, 0x3E19u); // 0.3f -> 0.15f
    }

    // Per-frame hardcoded 1/30 (0x3D088889) -> 1/60 (0x3C888889) timers and blend rates
    struct RateSite {
        const char *pattern;
        uint32_t movt_off;
        size_t expected;
    };
    // clang-format off
    constexpr RateSite rate_sites[] = {
        { "48 F6 89 00 C7 F8 C0 11 C7 F8 C4 11 ?? ?? ?? ?? C7 F8 8C 11 C3 F6 08 50", 20, 1 },
        { "48 F6 89 02 ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? C3 F6 08 52 08 EE 90 2A C9 18 20 EE 20 0A", 14, 1 },
        { "48 F6 89 00 21 68 C3 F6 08 50 00 EE 10 0A 08 1C ?? ?? ?? ??", 6, 1 },
        { "48 F6 89 01 C3 F6 08 51 81 EE 90 1B 04 F6 5C 60 E0 F9 8F 0C 60 EF A1 0D", 4, 1 },
        { "48 F6 89 01 C0 F8 10 27 C0 F8 30 2D C3 F6 08 51 C0 F8 34 2D", 12, 1 },
        { "48 F6 89 00 4A EF 22 2D C3 F6 08 50 40 EF A6 0D 86 EE 90 0B 62 EF A5 2D", 8, 1 },
        { "48 F6 89 01 C7 F8 3C 05 C3 F6 08 51 C7 F8 E0 86 C7 F8 EC 86", 8, 1 },
        { "48 F6 89 00 C3 F6 08 50 81 EE 90 0B 60 EF A1 0D F9 FF A0 11 C7 EF 10 2F", 4, 1 },
        { "48 F6 89 00 C3 F6 08 50 81 EE 90 0B 60 EF A1 0D F9 FF A0 11 F4 FF 21 1C F9 FF 21 11 04 F2 4C 60", 4, 2 },
        { "48 F6 89 03 C5 F8 C8 62 C3 F6 08 53 C5 F8 B8 22", 8, 1 },
    };
    // clang-format on
    for (const RateSite &site : rate_sites) {
        const std::vector<Address> hits = find_code(mem, module, parse_bytes(site.pattern));
        if (hits.size() != site.expected)
            continue;
        for (Address hit : hits)
            add_movt_toggle(toggles, hit + site.movt_off, 0x3D08u, 0x3C88u);
    }

    uppers.interval = interval;
    uppers.speed = speed;
    uppers.char_tick_v88_ret = char_v88 + 4;
    uppers.toggles = std::move(toggles);
    LOG_INFO("{}: Uppers 60 fps with the vblank above 60 Hz (guest code fix at 0x{:08X}, {} toggle patches)",
        module.module_name, disp_hook, uppers.toggles.size());
}

// Sword Art Online: Hollow Fragment (pole2) is a 60 Hz tick engine whose gameplay loops scale movement, animation,
// timers and fades by elapsed 60 Hz vcounts (from sceDisplayGetVcount), while pacing frames by looping
// sceDisplayWaitVblankStartCB until elapsed >= g_min_vblanks. Boot init sets g_min_vblanks = 2 (30 fps), and CriMana
// video playback temporarily saves/restores it around g_min_vblanks = 1. Hooking set/get_min_vblanks to use 1 when the
// vblank is above 60 Hz unlocks 60 fps at 1.0x speed while preserving the game's saved value across videos and live
// 60/120 Hz switches. Its CRI Atom sound server ticks from a display vblank callback, so we also gate that callback to
// once per 60 Hz vcount without enabling keep_60hz (which would force 2-vblank waits on sceDisplayWaitSetFrameBufCB).
struct {
    Address min_vblanks = 0; // g_min_vblanks (uint32_t)
    Address movie_save_ret = 0; // return address in movie_start saving g_min_vblanks before setting 1
    Address sound_mgr = 0; // pointer to CRI Atom sound manager loaded by the vblank callback
    std::atomic<uint32_t> game_min_vblanks{ 2 };
    std::atomic<bool> fast{ false };
    std::atomic<uint64_t> last_snd_vcount{ ~0ULL };
} sao;

void find_sao_frame_rate(EmuEnvState &emuenv, const SceKernelModuleInfo &module) {
    sao.min_vblanks = 0;
    sao.movie_save_ret = 0;
    sao.sound_mgr = 0;
    sao.game_min_vblanks.store(2u, std::memory_order_relaxed);
    sao.fast.store(false, std::memory_order_relaxed);
    sao.last_snd_vcount.store(~0ULL, std::memory_order_relaxed);

    MemState &mem = emuenv.mem;
    const auto find_one = [&](std::string_view pattern) {
        const std::vector<Address> sites = find_code(mem, module, parse_bytes(pattern));
        return sites.size() == 1 ? sites.front() : 0;
    };

    // Frame wait loop: calls sceDisplayWaitVblankStartCB, get_min_vblanks, sceDisplayGetVcount, loops while elapsed < min
    const Address wait_fn = find_one(
        "70 B5 ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 06 1C ?? ?? ?? ?? 21 68 05 1C 68 1A 00 28 01 DA 10 F5 80 30 B0 42 EF DB");
    // CriMana movie start: saves get_min_vblanks(), then calls set_min_vblanks(1)
    const Address movie_start = find_one(
        "10 B5 04 1C ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 08 60 01 20 ?? ?? ?? ?? 14 F1 10 00");
    // CRI Atom vblank callback: checks callback UID, loads *sound_mgr, calls sound server tick if non-null
    const Address snd_cb = find_one(
        "10 B5 ?? ?? ?? ?? ?? ?? ?? ?? 09 68 81 42 07 D1 ?? ?? ?? ?? ?? ?? ?? ?? 00 68 08 B1 ?? ?? ?? ?? 00 20 10 BD");
    if (!wait_fn || !movie_start || !snd_cb)
        return;

    const Address get_min = call_target(mem, wait_fn + 14);
    const Address set_min = get_min - 12;
    constexpr uint16_t set_min_tail[] = { 0x6008, 0x4770 }; // str r0,[r1]; bx lr
    constexpr uint16_t get_min_tail[] = { 0x6800, 0x4770 }; // ldr r0,[r0]; bx lr
    if (call_target(mem, wait_fn + 54) != get_min
        || call_target(mem, movie_start + 4) != get_min
        || call_target(mem, movie_start + 20) != set_min
        || !is_valid_addr_range_size(mem, set_min, 24)
        || !is_mov(mem, set_min, 0xF240, 1) || !is_mov(mem, set_min + 4, 0xF2C0, 1)
        || std::memcmp(Ptr<const uint8_t>(set_min + 8).get(mem), set_min_tail, sizeof(set_min_tail)) != 0
        || !is_mov(mem, get_min, 0xF240, 0) || !is_mov(mem, get_min + 4, 0xF2C0, 0)
        || std::memcmp(Ptr<const uint8_t>(get_min + 8).get(mem), get_min_tail, sizeof(get_min_tail)) != 0
        || !is_mov(mem, snd_cb + 16, 0xF240, 0) || !is_mov(mem, snd_cb + 20, 0xF2C0, 0))
        return;

    const Address min_vblanks = mov_value(mem, get_min, get_min + 4);
    const Address sound_mgr = mov_value(mem, snd_cb + 16, snd_cb + 20);
    if (mov_value(mem, set_min, set_min + 4) != min_vblanks
        || !is_valid_addr_range_size(mem, min_vblanks, sizeof(uint32_t))
        || !is_valid_addr_range_size(mem, sound_mgr, sizeof(Address)))
        return;

    const Address get_stub = create_hle_stub(mem, 0x6A4E8B21, "saoGetMinVblanks");
    const Address set_stub = create_hle_stub(mem, 0x6A4E8B22, "saoSetMinVblanks");
    const Address snd_stub = create_hle_stub(mem, 0x6A4E8B23, "saoSoundVblank");
    if (!get_stub || !set_stub || !snd_stub)
        return;

    const auto get_jump = branch_code(get_stub, false);
    const auto set_jump = branch_code(set_stub, false);
    const auto snd_call = branch_code(snd_stub, true);
    if (!write_guest_code(mem, get_min, get_jump.data(), sizeof(get_jump))
        || !write_guest_code(mem, set_min, set_jump.data(), sizeof(set_jump))
        || !write_guest_code(mem, snd_cb + 16, snd_call.data(), sizeof(snd_call)))
        return;

    sao.min_vblanks = min_vblanks;
    sao.movie_save_ret = movie_start + 8;
    sao.sound_mgr = sound_mgr;
    const uint32_t initial_min = *Ptr<const uint32_t>(min_vblanks).get(mem);
    if (initial_min != 0)
        sao.game_min_vblanks.store(initial_min, std::memory_order_relaxed);
    LOG_INFO("{}: Sword Art Online: Hollow Fragment 60 fps with the vblank above 60 Hz (guest code fix at 0x{:08X}, sound vblank at 0x{:08X})",
        module.module_name, get_min, snd_cb + 16);
}

// J-Stars Victory VS+ (OpVita) is built on Spike Chunsoft's SpLib engine, whose timers and 300-ticks/s counters scale
// from g_fps_float / g_fps_int (set to 30 at boot), while SpEffect particles have their own 30/60 Hz globals, 3D model
// animations step 60-fps keyframes by 2.0 per 30-fps frame, 2D Flash UI clips advance 1 integer frame per update, and
// ~32 battle callers convert 30-fps frame-data tables with (1/fps). Above 60 Hz vblank we switch g_fps and SpEffect to
// 60 Hz, return 1 logical vblank per frame so video pacing stays at 60/s, halve 3D animation/blend/turn/cutscene/ship
// steps, gate 2D Flash UI ticks to 30 Hz (passing goto transitions immediately), and keep 30-fps frame-data callers at
// 30 Hz (and 7 direct-add integer timers at 15/frame) via caller LR. One Piece: Burning Blood, on the same engine, shares
// this state, the frame sync and the UI gate (see find_one_piece_bb_frame_rate).
struct {
    const char *title = "J-Stars Victory VS+";
    uint32_t ui_root = 16; // offset of the root clip in a FlashPlayer, followed by its clip list
    Address fps_float = 0; // g_fps_float (float, 30.0f or 60.0f)
    Address fps_int = 0; // g_fps_int (uint32_t, 30 or 60)
    Address speff_ptr = 0; // pointer to SpEffect singleton (+4 = fps, +8 = 1/fps)
    Address time_state = 0; // Present frame timestamp buffer (32 bytes)
    Address vblank_cnt = 0; // vblank callback counter zeroed in Present
    Address main_vblanks_at = 0; // MainLoop EndFrame vblanks imm (movs r1,#2)
    Address fade_vblanks_at = 0; // FadeLoop EndFrame vblanks imm (movs r1,#1)
    Address fixed30_int_ret = 0; // return address in 150*fps accumulator that expects 30 at 60 fps
    std::vector<Address> fixed30_flt_rets; // sorted return addresses of 30-fps battle frame-data callers
    std::vector<Address> fixed15_int_rets; // sorted return addresses of direct-add/sub integer timers
    std::vector<TogglePatch> toggles;
    uint32_t game_fps = 30;
    int last_rate = 0;
    std::atomic<bool> fast{ false };
    std::atomic<uint32_t> frame_idx{ 0 };
    uint32_t ui_stepped_frame = 0;
    std::vector<Address> ui_stepped_players;
} jstars;

void jstars_sync_rate(EmuEnvState &emuenv, bool force_fps_write) {
    MemState &mem = emuenv.mem;
    const int rate = emuenv.display.active_vblank_rate.load(std::memory_order_relaxed);
    const bool fast = rate > 60;
    const bool prev_fast = jstars.fast.load(std::memory_order_relaxed);
    const uint32_t eff_fps = fast ? 60u : jstars.game_fps;
    const float eff_fps_f = static_cast<float>(eff_fps);

    if (fast != prev_fast) {
        jstars.fast.store(fast, std::memory_order_relaxed);
        for (const TogglePatch &patch : jstars.toggles)
            write_guest_code(mem, patch.at, (fast ? patch.fast : patch.slow).data(), patch.size);
        LOG_INFO("{}: {} fps", jstars.title, eff_fps);
    }

    if (rate != jstars.last_rate) {
        jstars.last_rate = rate;
        const uint32_t wait_60 = static_cast<uint32_t>(std::clamp(rate / 60, 1, 255));
        const uint16_t main_ins = static_cast<uint16_t>(0x2100u | (fast ? wait_60 : 2u));
        const uint16_t fade_ins = static_cast<uint16_t>(0x2100u | (fast ? wait_60 : 1u));
        if (jstars.main_vblanks_at)
            write_guest_code(mem, jstars.main_vblanks_at, &main_ins, sizeof(main_ins));
        if (jstars.fade_vblanks_at)
            write_guest_code(mem, jstars.fade_vblanks_at, &fade_ins, sizeof(fade_ins));
    }

    if (force_fps_write || fast != prev_fast) {
        if (jstars.fps_int && is_valid_addr_range_size(mem, jstars.fps_int, sizeof(uint32_t)))
            *Ptr<uint32_t>(jstars.fps_int).get(mem) = eff_fps;
        if (jstars.fps_float && is_valid_addr_range_size(mem, jstars.fps_float, sizeof(float)))
            *Ptr<float>(jstars.fps_float).get(mem) = eff_fps_f;
    }

    if (jstars.speff_ptr && is_valid_addr_range_size(mem, jstars.speff_ptr, sizeof(Address))) {
        const Address speff = *Ptr<const Address>(jstars.speff_ptr).get(mem);
        if (speff && is_valid_addr_range_size(mem, speff + 4, 2 * sizeof(float))) {
            float *const fields = Ptr<float>(speff + 4).get(mem);
            if ((fields[0] == 30.f || fields[0] == 60.f) && fields[0] != eff_fps_f) {
                fields[0] = eff_fps_f;
                fields[1] = 1.f / eff_fps_f;
            }
        }
    }
}

void jstars_reset(const char *title, uint32_t ui_root) {
    jstars.title = title;
    jstars.ui_root = ui_root;
    jstars.fps_float = 0;
    jstars.fps_int = 0;
    jstars.speff_ptr = 0;
    jstars.time_state = 0;
    jstars.vblank_cnt = 0;
    jstars.main_vblanks_at = 0;
    jstars.fade_vblanks_at = 0;
    jstars.fixed30_int_ret = 0;
    jstars.fixed30_flt_rets.clear();
    jstars.fixed15_int_rets.clear();
    jstars.toggles.clear();
    jstars.game_fps = 30;
    jstars.last_rate = 0;
    jstars.fast.store(false, std::memory_order_relaxed);
    jstars.frame_idx.store(0u, std::memory_order_relaxed);
    jstars.ui_stepped_frame = 0;
    jstars.ui_stepped_players.clear();
}

void find_jstars_frame_rate(EmuEnvState &emuenv, const SceKernelModuleInfo &module) {
    jstars_reset("J-Stars Victory VS+", 16);

    MemState &mem = emuenv.mem;
    const auto find_one = [&](std::string_view pattern) {
        const std::vector<Address> sites = find_code(mem, module, parse_bytes(pattern));
        return sites.size() == 1 ? sites.front() : 0;
    };
    const auto add_toggle = [&](std::vector<TogglePatch> &toggles, Address at, const void *slow_bytes, const void *fast_bytes, uint8_t size) {
        if (size > sizeof(TogglePatch::slow))
            return;
        TogglePatch patch{ .at = at, .size = size };
        std::memcpy(patch.slow.data(), slow_bytes, size);
        std::memcpy(patch.fast.data(), fast_bytes, size);
        toggles.push_back(patch);
    };
    const auto add_movt_toggle = [&](std::vector<TogglePatch> &toggles, Address at, uint32_t expected_slow, uint32_t fast_val) {
        const uint32_t reg = mov_reg(mem, at);
        if (!is_mov(mem, at, 0xF2C0, reg) || mov_immediate(mem, at) != expected_slow)
            return;
        const auto slow = thumb_mov(0xF2C0, reg, expected_slow);
        const auto fast = thumb_mov(0xF2C0, reg, fast_val);
        add_toggle(toggles, at, slow.data(), fast.data(), sizeof(slow));
    };

    // Contiguous SpLib frame-rate functions: SetFrameRate (+0), GetFrameRateFloat (+32), GetFrameRateInt (+46)
    const Address fps_funcs = find_one(
        "00 EE 10 0A ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? B8 EE 40 0A ?? ?? ?? ?? 08 60 82 ED 00 0A 70 47 "
        "?? ?? ?? ?? ?? ?? ?? ?? 90 ED 00 0A 70 47 ?? ?? ?? ?? ?? ?? ?? ?? 00 68 70 47");
    // Present: sceGxmDisplayQueueAddEntry -> timestamp update -> return game_vblanks
    const Address present = find_one(
        "?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? D2 E9 04 67 ?? ?? ?? ?? C2 E9 06 01 ?? ?? ?? ?? "
        "C2 E9 02 01 00 21 82 E8 C0 00 20 1C 19 60 05 9A");
    // MainLoop EndFrame(r4, 2) followed by 300-frame FadeLoop EndFrame(r4, 1)
    const Address main_loops = find_one(
        "21 68 20 1C D1 F8 94 20 02 21 90 47 CC E7 00 26 ?? ?? ?? ?? ?? ?? ?? ?? 00 68 A0 B9 D4 F8 84 08 10 F0 01 00 0F D1 "
        "B6 F5 96 7F 0C DA 21 68 20 1C D1 F8 90 10 88 47 21 68 20 1C D1 F8 94 20 01 21 90 47");
    if (!fps_funcs || !present || !main_loops)
        return;

    const Address set_fps = fps_funcs;
    const Address get_fps_flt = fps_funcs + 32;
    const Address get_fps_int = fps_funcs + 46;
    if (!is_mov(mem, set_fps + 4, 0xF240, 1) || !is_mov(mem, set_fps + 12, 0xF2C0, 1)
        || !is_mov(mem, set_fps + 8, 0xF240, 2) || !is_mov(mem, set_fps + 20, 0xF2C0, 2)
        || !is_mov(mem, get_fps_flt, 0xF240, 0) || !is_mov(mem, get_fps_flt + 4, 0xF2C0, 0)
        || !is_mov(mem, get_fps_int, 0xF240, 0) || !is_mov(mem, get_fps_int + 4, 0xF2C0, 0)
        || !is_mov(mem, present + 12, 0xF240, 2) || !is_mov(mem, present + 16, 0xF2C0, 2)
        || !is_mov(mem, present + 24, 0xF240, 3) || !is_mov(mem, present + 32, 0xF2C0, 3))
        return;

    const Address fps_float = mov_value(mem, get_fps_flt, get_fps_flt + 4);
    const Address fps_int = mov_value(mem, get_fps_int, get_fps_int + 4);
    const Address time_state = mov_value(mem, present + 12, present + 16);
    const Address vblank_cnt = mov_value(mem, present + 24, present + 32);
    if (mov_value(mem, set_fps + 8, set_fps + 20) != fps_float
        || mov_value(mem, set_fps + 4, set_fps + 12) != fps_int
        || !is_valid_addr_range_size(mem, fps_float, sizeof(float))
        || !is_valid_addr_range_size(mem, fps_int, sizeof(uint32_t))
        || !is_valid_addr_range_size(mem, time_state, 32)
        || !is_valid_addr_range_size(mem, vblank_cnt, sizeof(uint32_t)))
        return;

    Address speff_ptr = 0;
    if (const Address speff_init = find_one(
            "70 B5 05 1C ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 01 68 00 24 26 1C 01 B1 0C 1C B3 EE 0E 0A F7 EE 00 0A 00 20 C4 F2 F0 10 60 60")) {
        if (is_mov(mem, speff_init + 8, 0xF240, 0) && is_mov(mem, speff_init + 12, 0xF2C0, 0)) {
            const Address ptr = mov_value(mem, speff_init + 8, speff_init + 12);
            if (is_valid_addr_range_size(mem, ptr, sizeof(Address)))
                speff_ptr = ptr;
        }
    }

    // Classify GetFrameRateFloat and GetFrameRateInt callers before hooking them
    std::vector<Address> fixed30_flt_rets;
    std::vector<Address> fixed15_int_rets;
    Address fixed30_int_ret = 0;
    for (const SceKernelSegmentInfo &segment : module.segments) {
        if ((segment.perms & 1) == 0 || !segment.vaddr || segment.memsz < 40)
            continue;
        const Address seg_start = segment.vaddr.address();
        const Address seg_end = seg_start + segment.memsz - 40;
        const uint8_t *const code = segment.vaddr.cast<const uint8_t>().get(mem);
        const auto rd16 = [&](size_t off) {
            uint16_t v;
            std::memcpy(&v, code + off, sizeof(v));
            return v;
        };
        for (Address addr = seg_start; addr <= seg_end; addr += 2) {
            const size_t off = addr - seg_start;
            const uint16_t h0 = rd16(off);
            const uint16_t h1 = rd16(off + 2);
            if ((h0 & 0xF800) != 0xF000 || (h1 & 0xD000) != 0xD000)
                continue;
            const Address target = call_target(mem, addr);
            if (target == get_fps_flt) {
                // Skip second call of (20.0f * fps) * (1.0f / fps) canceling pair
                if (off >= 12 && (rd16(off - 12) & 0xF800) == 0xF000 && (rd16(off - 10) & 0xD000) == 0xD000
                    && call_target(mem, addr - 12) == get_fps_flt)
                    continue;
                // (s16 / fps) * 11.0f starts immediately with vdiv.f32 s0, s16, s0
                if (rd16(off + 4) == 0xEE88 && rd16(off + 6) == 0x0A00) {
                    fixed30_flt_rets.push_back(addr + 4);
                    continue;
                }
                bool vdiv = false, vcvt = false, vlit = false, vneg = false, vmul16 = false;
                for (size_t i = 4; i <= 34; i += 2) {
                    const uint16_t a = rd16(off + i);
                    const uint16_t b = rd16(off + i + 2);
                    if ((a == 0xEE80 && b == 0x0A80) || (a == 0xEE88 && b == 0x0A00))
                        vdiv = true;
                    if ((a == 0xEEF8 || a == 0xEEB8 || a == 0xEEBC) && (b & 0x0F40) == 0x0A40)
                        vcvt = true;
                    if ((a == 0xEEB2 && (b == 0x1A04 || b == 0x1A0E || b == 0x8A04))
                        || (a == 0xEEB3 && b == 0x1A04) || (a == 0xEEB1 && b == 0x8A08))
                        vlit = true;
                    if (a == 0xEEB1 && b == 0x0A40)
                        vneg = true;
                    if (a == 0xEE28 && b == 0x0A00)
                        vmul16 = true;
                }
                if (vdiv && (vcvt || vlit || vneg || vmul16))
                    fixed30_flt_rets.push_back(addr + 4);
            } else if (target == get_fps_int) {
                const uint16_t a0 = rd16(off + 4), a1 = rd16(off + 6), a2 = rd16(off + 8);
                const uint16_t a3 = rd16(off + 10), a4 = rd16(off + 12), a5 = rd16(off + 14), a6 = rd16(off + 16);
                if (a0 == 0x6AE1 && a1 == 0x180D && a2 == 0x62E5) {
                    fixed30_int_ret = addr + 4;
                } else if ((a0 == 0x1A24 && a1 == 0x2C00)
                    || ((a0 & 0xF83F) == 0x6831 && a1 == 0x1808)
                    || ((a0 & 0xFBF0) == 0xF240 && (a1 & 0x8F00) == 0x0100 && (a2 & 0xFBF0) == 0xF2C0 && (a3 & 0x8F00) == 0x0100
                        && ((a4 == 0x680A && a5 == 0x1810 && a6 == 0x6008) || (a4 == 0x6008 && a5 == 0x1C20)))) {
                    fixed15_int_rets.push_back(addr + 4);
                }
            }
        }
    }
    std::sort(fixed30_flt_rets.begin(), fixed30_flt_rets.end());
    std::sort(fixed15_int_rets.begin(), fixed15_int_rets.end());

    const Address set_stub = create_hle_stub(mem, 0x7B3E9A11, "jstarsSetFrameRate");
    const Address flt_stub = create_hle_stub(mem, 0x7B3E9A12, "jstarsGetFrameRateFloat");
    const Address int_stub = create_hle_stub(mem, 0x7B3E9A13, "jstarsGetFrameRateInt");
    const Address sync_stub = create_hle_stub(mem, 0x7B3E9A14, "jstarsSyncFrame");
    const Address ui_stub = create_hle_stub(mem, 0x7B3E9A15, "jstarsUiStepFlags");
    if (!set_stub || !flt_stub || !int_stub || !sync_stub || !ui_stub)
        return;

    const auto set_jump = branch_code(set_stub, false);
    const auto flt_jump = branch_code(flt_stub, false);
    const auto int_jump = branch_code(int_stub, false);
    const auto sync_call = branch_code(sync_stub, true);
    const std::array<uint16_t, 7> present_patch = {
        0x1C22, // adds r2, r4, #0 (game_vblanks)
        sync_call[0], sync_call[1], sync_call[2], sync_call[3], sync_call[4],
        0xE00B, // b.n +22 (to canary check)
    };
    if (!write_guest_code(mem, set_fps, set_jump.data(), sizeof(set_jump))
        || !write_guest_code(mem, get_fps_flt, flt_jump.data(), sizeof(flt_jump))
        || !write_guest_code(mem, get_fps_int, int_jump.data(), sizeof(int_jump))
        || !write_guest_code(mem, present + 12, present_patch.data(), sizeof(present_patch)))
        return;

    std::vector<TogglePatch> toggles;

    // 2D Flash UI FlashPlayer::Update: step the whole player tree atomically at 30 Hz (passing C++ goto transitions and
    // same-frame multi-step fast-forwards immediately so child clips recreated by SWF loops are never left unpopulated)
    if (const Address fp_update = find_one(
            "10 B5 04 1C 21 69 00 22 60 69 C1 F8 F4 20 ?? ?? ?? ?? 20 69 01 68 C9 68 88 47 10 BD")) {
        const auto ui_call = branch_code(ui_stub, true);
        const std::array<uint16_t, 11> ui_patch = {
            ui_call[0], ui_call[1], ui_call[2], ui_call[3], ui_call[4],
            0xB120, // cbz r0, +8 (pop {r4, pc})
            0x6801, // ldr r1, [r0, #0]
            0x68C9, // ldr r1, [r1, #12]
            0x4788, // blx r1
            0xBF00, // nop
            0xBF00, // nop
        };
        write_guest_code(mem, fp_update + 4, ui_patch.data(), sizeof(ui_patch));
    }

    // 3D model / character / stage / effect keyframe stepper: cur += step * 0.5f at 60 fps (reuses s2 = 0.5f)
    if (const Address anim_step = find_one(
            "D4 ED 01 0A 00 21 62 69 00 2A A1 63 C4 ED 02 0A 90 ED 07 8A 3A D0 94 ED 03 0A B6 EE 00 1A 30 EE 80 0A 84 ED 01 0A 30 EE 01 0A")) {
        constexpr uint16_t fast_step[] = {
            0xEE40, 0x0A01, // vmla.f32 s1, s0, s2
            0xEDC4, 0x0A01, // vstr s1, [r4, #4]
            0xEE30, 0x0A81, // vadd.f32 s0, s1, s2
        };
        add_toggle(toggles, anim_step + 30, Ptr<const uint8_t>(anim_step + 30).get(mem), fast_step, sizeof(fast_step));
    }

    // 3D character animation crossfade blend step: 1.0f / blend_frames -> 0.5f / blend_frames at 60 fps
    if (const Address anim_blend = find_one(
            "20 DD 00 EE 10 1A F7 EE 00 0A 20 1C B8 EE C0 0A 80 EE 80 0A ?? ?? ?? ??")) {
        constexpr uint16_t vmov_s1_half[] = { 0xEEF6, 0x0A00 }; // vmov.f32 s1, #0.5
        add_toggle(toggles, anim_blend + 6, Ptr<const uint8_t>(anim_blend + 6).get(mem), vmov_s1_half, sizeof(vmov_s1_half));
    }

    // Battle character raw per-frame speed [r7+0x75c] (turn/action frame/lift) halved at 60 fps while [r7+0x760] stays speed/fps
    if (const Address char_75c = find_one(
            "78 68 ?? ?? ?? ?? B0 EE 40 8A ?? ?? ?? ?? F7 EE 00 0A 40 F2 5C 70 38 18 4F F4 EC 61 80 ED 00 8A "
            "80 EE 80 0A 79 18 07 F2 EC 60 20 EE 08 8A 81 ED 00 8A")) {
        constexpr uint16_t char_rewrite[] = {
            0xEEF7, 0x0A00, // vmov.f32 s1, #1.0
            0xEEB7, 0x1A00, // vmov.f32 s2, #1.0 (toggled to #0.5 at 60 fps)
            0xEE28, 0x1A01, // vmul.f32 s2, s16, s2
            0xF207, 0x705C, // addw r0, r7, #0x75c
            0xED80, 0x1A00, // vstr s2, [r0]
            0xEE80, 0x0A80, // vdiv.f32 s0, s1, s0
            0xEE20, 0x8A08, // vmul.f32 s16, s0, s16
            0xED80, 0x8A01, // vstr s16, [r0, #4] ([r7+0x760])
            0x3870, // subs r0, #0x70 (r7+0x6ec)
            0xBF00, // nop
        };
        constexpr uint16_t vmov_s2_1[] = { 0xEEB7, 0x1A00 };
        constexpr uint16_t vmov_s2_half[] = { 0xEEB6, 0x1A00 };
        if (write_guest_code(mem, char_75c + 14, char_rewrite, sizeof(char_rewrite)))
            add_toggle(toggles, char_75c + 18, vmov_s2_1, vmov_s2_half, sizeof(vmov_s2_1));
    }

    // Cutscene / camera timeline: 1/30f (0x3D088889) -> 1/60f (0x3C888889)
    if (const Address cutscene_dt = find_one(
            "48 F6 89 00 9B ED EA 0A D9 ED 58 0A C3 F6 08 50 01 EE 10 0A 40 EE 01 0A C9 ED 58 0A"))
        add_movt_toggle(toggles, cutscene_dt + 12, 0x3D08u, 0x3C88u);

    // J-Adventure ship jump / sail physics dt [rX+0xfc]: 1/30f -> 1/60f (4 init sites)
    const std::vector<Address> ship_a = find_code(mem, module, parse_bytes(
        "4C F6 CD 40 ?? ED 3D 0A ?? F8 08 11 C4 F2 1C 10 ?? F8 F8 00 48 F6 89 01 C3 F6 08 51 ?? F8 FC 10"));
    if (ship_a.size() == 2) {
        for (Address s : ship_a)
            add_movt_toggle(toggles, s + 24, 0x3D08u, 0x3C88u);
    }
    const std::vector<Address> ship_b = find_code(mem, module, parse_bytes(
        "4C F6 CD 40 ?? ED 3D ?? ?? F8 08 11 C4 F2 1C 10 ?? F8 F8 00 48 F6 89 01 ?? F8 BC 42 C3 F6 08 51"));
    if (ship_b.size() == 2) {
        for (Address s : ship_b)
            add_movt_toggle(toggles, s + 28, 0x3D08u, 0x3C88u);
    }

    jstars.fps_float = fps_float;
    jstars.fps_int = fps_int;
    jstars.speff_ptr = speff_ptr;
    jstars.time_state = time_state;
    jstars.vblank_cnt = vblank_cnt;
    jstars.main_vblanks_at = main_loops + 8;
    jstars.fade_vblanks_at = main_loops + 62;
    jstars.fixed30_int_ret = fixed30_int_ret;
    jstars.fixed30_flt_rets = std::move(fixed30_flt_rets);
    jstars.fixed15_int_rets = std::move(fixed15_int_rets);
    jstars.toggles = std::move(toggles);
    LOG_INFO("{}: J-Stars Victory VS+ 60 fps with the vblank above 60 Hz (guest code fix at 0x{:08X}, {} toggles, {} fixed30 flt, {} fixed15 int)",
        module.module_name, present + 12, jstars.toggles.size(), jstars.fixed30_flt_rets.size(), jstars.fixed15_int_rets.size());
}

// Encodes a 32-bit Thumb BL from `from` to `target`
std::array<uint16_t, 2> thumb_bl(Address from, Address target) {
    const int32_t diff = static_cast<int32_t>(target - (from + 4));
    const uint32_t s = (diff >> 24) & 1u;
    const uint32_t j1 = (~((diff >> 23) ^ s)) & 1u;
    const uint32_t j2 = (~((diff >> 22) ^ s)) & 1u;
    const uint32_t imm10 = (diff >> 12) & 0x3FFu;
    const uint32_t imm11 = (diff >> 1) & 0x7FFu;
    return {
        static_cast<uint16_t>(0xF000u | (s << 10) | imm10),
        static_cast<uint16_t>(0xD000u | (j1 << 13) | (j2 << 11) | imm11),
    };
}

// Hyperdevotion Noire: Goddess Black Heart (VitaMain, identical eboot on US PCSE00568 and EU PCSB00701) locks itself
// to 30 fps via its N6Kernel scheduler (vblanks_per_frame = 2, fps = 30), while VSynch Thread drives both 60 Hz
// vblank callbacks (CSound fades, etc.) and the game frame semaphore from sceDisplayWaitVblankStart. Above 60 Hz
// vblank, we keep VSynch Thread paced to native 60 Hz (vcount_60hz) while GXM display waits run un-gated, switch
// vblanks_per_frame to 1 and fps to 60, keep the 15 duration-converter callers of get_vblanks at 2 via caller LR,
// halve get_frame_scale_f32 to 0.5f while keeping 3D model animation constructors and ExIllusion VFX at 30 fps (so
// live 30/60 switching scales already-loaded 3D models cleanly while SpriteStudio 2D UI uses 60 fps), disable
// CModelAnimeBase/CModelNodeAnime/CModelUVAnime's 30-fps time-grid snapping (otherwise 0.5-frame increments round up
// at 2x speed and stall permanently at t = 0.5s where 15.499999 rounds back down to 15), double frame
// and delay counts in CMoveAdd/CMoveAcc/CMoveAaa::Start, halve ActionScript/EventScript VM accumulator steps, and
// halve per-frame constants in CPad repeat, CBattleCamera, GameMenu::CViewModel, CCharMoveFly, CBattle ambient spin,
// CEvtQuake, and CMovie skip fade.
struct {
    Address mgr_ptr = 0; // pointer to N6Kernel frame scheduler (+0x58 vblanks, +0x60 fps, +0x64 scale)
    Address pad_mgr_ptr = 0; // pointer to CPadManager (+4 = CPad, +48 initial repeat[13], +100 interval[13])
    Address action_vm_ret = 0; // LR of ActionScriptVM::Update's noireScriptVmSteps call (16-bit step counter at +0x26c)
    std::vector<Address> duration_vblank_rets; // sorted LR of get_vblanks callers that convert 30-fps frames to 60 Hz ticks
    std::vector<Address> real_fps_rets; // sorted LR of get_fps callers that should see 60 at 60 fps (SpriteStudio, profilers)
    std::vector<TogglePatch> toggles;
    std::atomic<bool> fast{ false };
    std::atomic<uint64_t> last_vcount_60hz{ 0 };
} noire;

void noire_sync_rate(EmuEnvState &emuenv) {
    MemState &mem = emuenv.mem;
    const bool fast = emuenv.display.active_vblank_rate.load(std::memory_order_relaxed) > 60;
    const bool prev_fast = noire.fast.load(std::memory_order_relaxed);

    if (fast != prev_fast) {
        noire.fast.store(fast, std::memory_order_relaxed);
        for (const TogglePatch &patch : noire.toggles)
            write_guest_code(mem, patch.at, (fast ? patch.fast : patch.slow).data(), patch.size);
        LOG_INFO("Hyperdevotion Noire: {} fps", fast ? 60 : 30);
    }

    if (noire.mgr_ptr && is_valid_addr_range_size(mem, noire.mgr_ptr, sizeof(Address))) {
        const Address mgr = *Ptr<const Address>(noire.mgr_ptr).get(mem);
        if (mgr && is_valid_addr_range_size(mem, mgr + 0x58, 16)) {
            uint32_t &vblanks = *Ptr<uint32_t>(mgr + 0x58).get(mem);
            uint32_t &fps = *Ptr<uint32_t>(mgr + 0x60).get(mem);
            const uint32_t want_vblanks = fast ? 1u : 2u;
            const uint32_t want_fps = fast ? 60u : 30u;
            if ((vblanks == 1u || vblanks == 2u) && (vblanks != want_vblanks || fps != want_fps)) {
                vblanks = want_vblanks;
                fps = want_fps;
            }
        }
    }

    if (noire.pad_mgr_ptr && is_valid_addr_range_size(mem, noire.pad_mgr_ptr, sizeof(Address))) {
        const Address pad_mgr = *Ptr<const Address>(noire.pad_mgr_ptr).get(mem);
        const Address pad = pad_mgr ? pad_mgr + 4 : 0;
        if (pad && is_valid_addr_range_size(mem, pad + 48, 104)) {
            uint32_t *const initial = Ptr<uint32_t>(pad + 48).get(mem);
            uint32_t *const interval = Ptr<uint32_t>(pad + 100).get(mem);
            const uint32_t want_init = fast ? 16u : 8u;
            const uint32_t want_int = fast ? 4u : 2u;
            if ((initial[0] == 8u || initial[0] == 16u) && initial[0] != want_init) {
                for (int i = 0; i < 13; ++i) {
                    if (initial[i] == 8u || initial[i] == 16u)
                        initial[i] = want_init;
                    if (interval[i] == 2u || interval[i] == 4u)
                        interval[i] = want_int;
                }
            }
        }
    }
}

void find_hyperdevotion_noire_frame_rate(EmuEnvState &emuenv, const SceKernelModuleInfo &module) {
    noire.mgr_ptr = 0;
    noire.pad_mgr_ptr = 0;
    noire.action_vm_ret = 0;
    noire.duration_vblank_rets.clear();
    noire.real_fps_rets.clear();
    noire.toggles.clear();
    noire.fast.store(false, std::memory_order_relaxed);
    noire.last_vcount_60hz.store(0, std::memory_order_relaxed);

    MemState &mem = emuenv.mem;
    const auto find_one = [&](std::string_view pattern) {
        const std::vector<Address> sites = find_code(mem, module, parse_bytes(pattern));
        return sites.size() == 1 ? sites.front() : 0;
    };
    const auto add_toggle = [&](std::vector<TogglePatch> &toggles, Address at, const void *slow_bytes, const void *fast_bytes, uint8_t size) {
        if (size > sizeof(TogglePatch::slow))
            return;
        TogglePatch patch{ .at = at, .size = size };
        std::memcpy(patch.slow.data(), slow_bytes, size);
        std::memcpy(patch.fast.data(), fast_bytes, size);
        toggles.push_back(patch);
    };
    const auto add_movt_toggle = [&](std::vector<TogglePatch> &toggles, Address at, uint32_t expected_slow, uint32_t fast_val) {
        const uint32_t reg = mov_reg(mem, at);
        if (!is_mov(mem, at, 0xF2C0, reg) || mov_immediate(mem, at) != expected_slow)
            return;
        const auto slow = thumb_mov(0xF2C0, reg, expected_slow);
        const auto fast = thumb_mov(0xF2C0, reg, fast_val);
        add_toggle(toggles, at, slow.data(), fast.data(), sizeof(slow));
    };

    // VitaMain is a generic SDK module name, so require all core Hyperdevotion Noire signatures to match strictly.
    const Address vsync_fn = find_one(
        "70 B5 0C 68 94 F8 14 06 48 B9 ?? ?? ?? ?? D4 F8 10 06 ?? ?? ?? ?? 94 F8 14 06 00 28 F5 D0");
    const std::vector<Address> script_vms = find_code(mem, module, parse_bytes(
        "70 B5 05 1C 95 ED 77 0A D5 ED 78 0A 30 EE 20 0A FD EE C0 0A BD EE C0 1A F8 EE E0 0A 11 EE 10 4A 00 2C 30 EE 60 0A 85 ED 77 0A 04 DD 28 1C"));
    const Address cmove_add = find_one(
        "81 80 89 B2 11 B9 C0 ED 02 0A 0E E0 01 EE 10 1A 70 EE C0 1A 80 ED 02 0A C0 ED 03 0A C2 80 B8 EE 41 0A 81 EE 80 0A 80 ED 04 0A 70 47");
    const std::vector<Address> cmove_acc_aaa = find_code(mem, module, parse_bytes(
        "81 82 81 80 89 B2 11 B9 C0 ED 02 0A 1A E0 30 EE C0 1A F0 EE 00 1A 02 EE 10 1A 80 ED 02 0A C2 80 80 ED 06 0A 21 EE 21 1A F8 EE 42 1A"));
    if (!vsync_fn || script_vms.size() != 2 || !cmove_add || cmove_acc_aaa.size() != 2)
        return;

    // Locate the contiguous scheduler getters: get_vblanks (+0), get_fps (+18), get_frame_scale_f32 (+36)
    Address sched_getters = 0;
    Address mgr_ptr = 0;
    constexpr uint8_t scale_body[] = { 0x90, 0xED, 0x19, 0x0A, 0x70, 0x47 }; // vldr s0, [r0, #100]; bx lr
    for (Address cand : find_code(mem, module, parse_bytes(
             "10 B5 ?? ?? ?? ?? ?? ?? ?? ?? 00 68 ?? ?? ?? ?? 10 BD "
             "10 B5 ?? ?? ?? ?? ?? ?? ?? ?? 00 68 ?? ?? ?? ?? 10 BD "
             "10 B5 ?? ?? ?? ?? ?? ?? ?? ?? 00 68 ?? ?? ?? ?? 10 BD"))) {
        if (!is_mov(mem, cand + 2, 0xF240, 0) || !is_mov(mem, cand + 6, 0xF2C0, 0)
            || !is_mov(mem, cand + 20, 0xF240, 0) || !is_mov(mem, cand + 24, 0xF2C0, 0)
            || !is_mov(mem, cand + 38, 0xF240, 0) || !is_mov(mem, cand + 42, 0xF2C0, 0))
            continue;
        const Address p0 = mov_value(mem, cand + 2, cand + 6);
        const Address p1 = mov_value(mem, cand + 20, cand + 24);
        const Address p2 = mov_value(mem, cand + 38, cand + 42);
        const Address t2 = call_target(mem, cand + 48);
        if (p0 == p1 && p1 == p2 && is_valid_addr_range_size(mem, p0, sizeof(Address))
            && is_valid_addr_range_size(mem, t2, sizeof(scale_body))
            && std::memcmp(Ptr<const uint8_t>(t2).get(mem), scale_body, sizeof(scale_body)) == 0) {
            sched_getters = cand;
            mgr_ptr = p0;
            break;
        }
    }
    if (!sched_getters || !mgr_ptr)
        return;

    const Address get_vblanks = sched_getters;
    const Address get_fps = sched_getters + 18;
    const Address get_scale = sched_getters + 36;
    const Address signal_fn = call_target(mem, vsync_fn + 18);

    // Classify get_vblanks and get_fps callers before hooking them
    std::vector<Address> duration_vblank_rets;
    std::vector<Address> real_fps_rets;
    for (const SceKernelSegmentInfo &segment : module.segments) {
        if ((segment.perms & 1) == 0 || !segment.vaddr || segment.memsz < 24)
            continue;
        const Address seg_start = segment.vaddr.address();
        const Address seg_end = seg_start + segment.memsz - 24;
        const uint8_t *const code = segment.vaddr.cast<const uint8_t>().get(mem);
        const auto rd16 = [&](size_t off) {
            uint16_t v;
            std::memcpy(&v, code + off, sizeof(v));
            return v;
        };
        for (Address addr = seg_start; addr <= seg_end; addr += 2) {
            const size_t off = addr - seg_start;
            const uint16_t h0 = rd16(off);
            const uint16_t h1 = rd16(off + 2);
            if ((h0 & 0xF800) != 0xF000 || (h1 & 0xD000) != 0xD000)
                continue;
            const Address target = call_target(mem, addr);
            if (target == get_vblanks) {
                // Duration converters multiply the returned vblanks count via mul.w rD, rN, r0 within +4..+8 bytes
                for (size_t i = 4; i <= 8; i += 2) {
                    const uint16_t a = rd16(off + i);
                    const uint16_t b = rd16(off + i + 2);
                    if ((a & 0xFFF0) == 0xFB00 && (b & 0xF0FF) == 0xF000) {
                        duration_vblank_rets.push_back(addr + 4);
                        break;
                    }
                }
            } else if (target == get_fps) {
                // SpriteStudio (vmov s0,r0; vldr s1,[r4,#228]) and the two frame-time profilers (vmov s0,r0; movw #0x8480; movt #0x412e)
                const uint16_t a0 = rd16(off + 4), a1 = rd16(off + 6);
                const uint16_t a2 = rd16(off + 8), a3 = rd16(off + 10);
                const uint16_t a4 = rd16(off + 12), a5 = rd16(off + 14);
                if (a0 == 0xEE00 && a1 == 0x0A10
                    && ((a2 == 0xEDD4 && a3 == 0x0A39)
                        || (a2 == 0xF248 && a3 == 0x4080 && a4 == 0xF2C4 && a5 == 0x102E)))
                    real_fps_rets.push_back(addr + 4);
            }
        }
    }
    std::sort(duration_vblank_rets.begin(), duration_vblank_rets.end());
    std::sort(real_fps_rets.begin(), real_fps_rets.end());

    const Address wait_stub = create_hle_stub(mem, 0x8C4F2A11, "noireWaitVblank60Hz");
    const Address vblanks_stub = create_hle_stub(mem, 0x8C4F2A12, "noireGetVblanks");
    const Address fps_stub = create_hle_stub(mem, 0x8C4F2A13, "noireGetFps");
    const Address scale_stub = create_hle_stub(mem, 0x8C4F2A14, "noireGetFrameScale");
    const Address move_add_stub = create_hle_stub(mem, 0x8C4F2A15, "noireMoveAddStart");
    const Address move_acc_stub = create_hle_stub(mem, 0x8C4F2A16, "noireMoveAccStart");
    const Address script_steps_stub = create_hle_stub(mem, 0x8C4F2A17, "noireScriptVmSteps");
    if (!wait_stub || !vblanks_stub || !fps_stub || !scale_stub || !move_add_stub || !move_acc_stub || !script_steps_stub)
        return;

    const auto wait_call = branch_code(wait_stub, true);
    const auto sig_bl = thumb_bl(vsync_fn + 24, signal_fn);
    const std::array<uint16_t, 10> vsync_patch = {
        wait_call[0], wait_call[1], wait_call[2], wait_call[3], wait_call[4],
        0xF8D4, 0x0610, // ldr.w r0, [r4, #0x610]
        sig_bl[0], sig_bl[1], // bl signal_fn
        0xE7F2, // b.n vsync_fn + 4 (check stop flag)
    };
    const auto vblanks_jump = branch_code(vblanks_stub, false);
    const auto fps_jump = branch_code(fps_stub, false);
    const auto scale_jump = branch_code(scale_stub, false);
    const auto move_add_jump = branch_code(move_add_stub, false);
    const auto move_acc_jump = branch_code(move_acc_stub, false);
    if (!write_guest_code(mem, vsync_fn + 10, vsync_patch.data(), sizeof(vsync_patch))
        || !write_guest_code(mem, get_vblanks, vblanks_jump.data(), sizeof(vblanks_jump))
        || !write_guest_code(mem, get_fps, fps_jump.data(), sizeof(fps_jump))
        || !write_guest_code(mem, get_scale, scale_jump.data(), sizeof(scale_jump))
        || !write_guest_code(mem, cmove_add, move_add_jump.data(), sizeof(move_add_jump))
        || !write_guest_code(mem, cmove_acc_aaa[0], move_acc_jump.data(), sizeof(move_acc_jump))
        || !write_guest_code(mem, cmove_acc_aaa[1], move_acc_jump.data(), sizeof(move_acc_jump)))
        return;

    std::vector<TogglePatch> toggles;

    // ActionScriptVM::Update and EventScriptVM::Update: halve accumulator steps at 60 fps on per-frame ticks
    // while keeping the first tick after create/reset (step_count == 0) at 1 step so synchronous one-shot
    // EventScriptVM callers (chapter/stage setup, PartyAdd, menu lists) still execute immediately.
    const auto vm_call = branch_code(script_steps_stub, true);
    const std::array<uint16_t, 7> vm_patch = {
        vm_call[0], vm_call[1], vm_call[2], vm_call[3], vm_call[4],
        0x1C04, // adds r4, r0, #0 (sets flags for ble.n)
        0xE00B, // b.n vm + 42 (ble.n skip_loop)
    };
    for (Address vm : script_vms) {
        if (is_valid_addr_range_size(mem, vm - 10, sizeof(uint16_t))
            && *Ptr<const uint16_t>(vm - 10).get(mem) == 0xF8A7u) // ActionScriptVM::Step ends with strh.w r0, [r7, #0x26c]
            noire.action_vm_ret = vm + 14;
        write_guest_code(mem, vm + 4, vm_patch.data(), sizeof(vm_patch));
    }

    // CPad constructor default repeat delay (8 -> 16) and interval (2 -> 4), plus live pointer for runtime toggling
    if (const Address cpad_ctor = find_one("C4 F8 CC 00 08 20 10 63 02 20 50 66 01 39 02 F1 04 02 F7 D1 20 1C")) {
        constexpr uint16_t init_slow = 0x2008, init_fast = 0x2010;
        constexpr uint16_t int_slow = 0x2002, int_fast = 0x2004;
        add_toggle(toggles, cpad_ctor + 4, &init_slow, &init_fast, sizeof(init_slow));
        add_toggle(toggles, cpad_ctor + 8, &int_slow, &int_fast, sizeof(int_slow));
    }
    if (const Address pad_getter = find_one(
            "10 B5 ?? ?? ?? ?? ?? ?? ?? ?? 00 68 04 30 ?? ?? ?? ?? 10 BD 10 B5 ?? ?? ?? ?? ?? ?? ?? ?? 00 68 04 30 ?? ?? ?? ?? 10 BD")) {
        if (is_mov(mem, pad_getter + 2, 0xF240, 0) && is_mov(mem, pad_getter + 6, 0xF2C0, 0)) {
            const Address ptr = mov_value(mem, pad_getter + 2, pad_getter + 6);
            if (is_valid_addr_range_size(mem, ptr, sizeof(Address)))
                noire.pad_mgr_ptr = ptr;
        }
    }

    // CCharMoveFly air/jump wait countdown: -1.0f -> -0.5f (both normal step and 2x battle-speed extra step)
    if (const Address fly = find_one("97 ED 09 0A FF EE 00 0A ?? ?? ?? ?? ?? ?? ?? ?? 30 EE 20 0A 04 68 87 ED 09 0A 6C B9")) {
        constexpr uint16_t neg_one[] = { 0xEEFF, 0x0A00 };
        constexpr uint16_t neg_half[] = { 0xEEFE, 0x0A00 };
        add_toggle(toggles, fly + 4, neg_one, neg_half, sizeof(neg_one));
        if (std::memcmp(Ptr<const uint8_t>(fly + 80).get(mem), neg_one, sizeof(neg_one)) == 0)
            add_toggle(toggles, fly + 80, neg_one, neg_half, sizeof(neg_one));
    }

    // CBattle ambient spin angle (3.0f -> 1.5f) and integer ring phase (+16 -> +8)
    if (const Address spin = find_one("F6 EE 00 0A 49 F6 9A 10 B0 EE 08 1A C3 F6 D9 70 01 EE 90 0A")) {
        constexpr uint16_t three[] = { 0xEEB0, 0x1A08 };
        constexpr uint16_t one_half[] = { 0xEEB7, 0x1A08 };
        constexpr uint16_t add_16[] = { 0xF111, 0x0010 };
        constexpr uint16_t add_8[] = { 0xF111, 0x0008 };
        add_toggle(toggles, spin + 8, three, one_half, sizeof(three));
        if (std::memcmp(Ptr<const uint8_t>(spin + 90).get(mem), add_16, sizeof(add_16)) == 0)
            add_toggle(toggles, spin + 90, add_16, add_8, sizeof(add_16));
    }

    // CEvtQuake::Start duration frames: uxth r2, r2 -> lsls r2, r2, #1
    if (const Address quake = find_one("0B 1C 01 21 01 71 92 B2 02 82 DB B2 83 82 02 B9 81 74 70 47 00 21 81 74 01 71 81 60 C1 60 70 47")) {
        constexpr uint16_t uxth_r2 = 0xB292;
        constexpr uint16_t lsl1_r2 = 0x0052;
        add_toggle(toggles, quake + 6, &uxth_r2, &lsl1_r2, sizeof(uxth_r2));
    }

    // CBattleCamera manual stick rotation (0.1f -> 0.05f) and zoom (0.5f -> 0.25f)
    if (const Address cam1 = find_one("4C F6 CD 40 C3 F6 CC 50 08 EE 10 0A ?? ?? ?? ?? ?? ?? ?? ?? D2 ED 00 0A D4 ED 79 8A 00 20 03 21 40 EE 08 0A C2 ED 00 0A"))
        add_movt_toggle(toggles, cam1 + 4, 0x3DCCu, 0x3D4Cu);
    constexpr uint16_t vmov_s0_half[] = { 0xEEB6, 0x0A00 };
    constexpr uint16_t vmov_s0_quarter[] = { 0xEEB5, 0x0A00 };
    if (const Address zoom1a = find_one("5F F4 80 72 ?? ?? ?? ?? 00 28 00 F0 B5 80 B6 EE 00 0A D4 ED 78 0A 4E F6 85 30 C3 F6 C1 70"))
        add_toggle(toggles, zoom1a + 14, vmov_s0_half, vmov_s0_quarter, sizeof(vmov_s0_half));
    if (const Address zoom1b = find_one("5F F4 00 72 ?? ?? ?? ?? 00 28 3F F4 5B AF B6 EE 00 0A D4 ED 78 0A 00 20 C4 F2 10 20"))
        add_toggle(toggles, zoom1b + 14, vmov_s0_half, vmov_s0_quarter, sizeof(vmov_s0_half));
    if (const Address cam2a = find_one("94 ED 79 8A 00 20 01 21 ?? ?? ?? ?? 4C F6 CD 40 C3 F6 CC 50 00 EE 90 0A ?? ?? ?? ?? ?? ?? ?? ?? 00 EE 60 8A"))
        add_movt_toggle(toggles, cam2a + 16, 0x3DCCu, 0x3D4Cu);
    if (const Address cam2b = find_one("94 ED 7A 8A 00 20 00 21 ?? ?? ?? ?? 4C F6 CD 40 C3 F6 CC 50 00 EE 90 0A 00 EE 20 8A B0 EE 48 0A 84 ED 7A 8A"))
        add_movt_toggle(toggles, cam2b + 16, 0x3DCCu, 0x3D4Cu);

    // GameMenu::CViewModel (Equipment & Bestiary 3D preview) stick pan/rotate/zoom: ±20.0f -> ±10.0f, ±10.0f -> ±5.0f
    if (const Address vm_rot = find_one("D0 ED 30 0A 30 EE C0 0A 80 ED 30 0A 70 47 90 ED 28 1A D0 ED E6 0A 31 EE 40 0A B4 EE 60 0A 80 ED")) {
        const Address vm_zoom = vm_rot - 100;
        const Address vm_panx = vm_rot + 14;
        const Address vm_pany = vm_rot + 70;
        for (const SceKernelSegmentInfo &segment : module.segments) {
            if ((segment.perms & 1) == 0 || !segment.vaddr || segment.memsz < 16)
                continue;
            const Address seg_start = segment.vaddr.address();
            const Address seg_end = seg_start + segment.memsz - 4;
            const uint8_t *const code = segment.vaddr.cast<const uint8_t>().get(mem);
            const auto rd16 = [&](size_t off) {
                uint16_t v;
                std::memcpy(&v, code + off, sizeof(v));
                return v;
            };
            for (Address addr = seg_start + 8; addr <= seg_end; addr += 2) {
                const size_t off = addr - seg_start;
                const uint16_t h0 = rd16(off), h1 = rd16(off + 2);
                if ((h0 & 0xF800) != 0xF000 || (h1 & 0xD000) != 0xD000)
                    continue;
                const Address target = call_target(mem, addr);
                if (target != vm_zoom && target != vm_rot && target != vm_panx && target != vm_pany)
                    continue;
                for (size_t back : { 4u, 6u, 8u }) {
                    const uint16_t v0 = rd16(off - back), v1 = rd16(off - back + 2);
                    if (v1 == 0x0A04 && (v0 == 0xEEB3 || v0 == 0xEEBB || v0 == 0xEEB2 || v0 == 0xEEBA)) {
                        const uint16_t slow[] = { v0, v1 };
                        const uint16_t fast[] = { static_cast<uint16_t>(v0 - 1u), v1 }; // halve exponent: ±20->±10, ±10->±5
                        add_toggle(toggles, addr - static_cast<Address>(back), slow, fast, sizeof(slow));
                        break;
                    }
                }
            }
        }
    }

    // CMovie skip fade step: 0.0625f (0x3D800000) -> 0.03125f (0x3D000000)
    if (const Address movie_fade = find_one("00 25 ?? ?? ?? ?? 02 1C A0 68 06 D1 5F F0 76 50 25 61 02 21 60 61 21 71 D4 E7 08 B1")) {
        constexpr uint16_t fade_slow[] = { 0xF05F, 0x5076 };
        constexpr uint16_t fade_fast[] = { 0xF05F, 0x5074 };
        add_toggle(toggles, movie_fade + 12, fade_slow, fade_fast, sizeof(fade_slow));
    }

    // CModelAnimeBase::UpdateTrack and CModelNodeAnime/CModelUVAnime time queries snap cur_time to multiples of
    // (frame_period * speed). At 60 fps each tick adds 0.5 * frame_period * speed, so frames 0..14 round up every
    // tick (2x speed) and frame 15 (t = 0.5s) divides to 15.499999 and rounds back down to 15 forever, freezing
    // every 3D character animation longer than 15 frames and wedging battle moves/skills waiting on it. Skip the
    // snap at 60 fps (the built-in 1e-5f end/loop epsilon handles float drift cleanly).
    if (const Address track_snap = find_one("D8 ED 02 0A 98 ED 04 1A 20 EE 81 8A B5 EE 40 8A F1 EE 10 FA 20 D0 C0 EE")) {
        constexpr uint16_t beq_skip = 0xD020; // beq.n +0x40 (skip snap only when unit == 0)
        constexpr uint16_t b_skip = 0xE020; // b.n +0x40 (always skip snap at 60 fps)
        add_toggle(toggles, track_snap + 20, &beq_skip, &b_skip, sizeof(beq_skip));
    }
    constexpr uint16_t nop2[] = { 0xBF00, 0xBF00 };
    if (const Address next_frame_snap = find_one("D4 ED 02 0A 94 ED 03 1A 69 EE A0 0A 20 1C 20 EE 81 1A 01 EE 00 8A B0 EE 48 0A ?? ?? ?? ?? F4 EE"))
        add_toggle(toggles, next_frame_snap + 26, Ptr<const uint8_t>(next_frame_snap + 26).get(mem), nop2, sizeof(nop2));
    if (const Address node_time_snap = find_one("10 FA B8 BF B0 EE 61 0A 61 EE 20 0A EF F7 BF F9 9C E0"))
        add_toggle(toggles, node_time_snap + 12, Ptr<const uint8_t>(node_time_snap + 12).get(mem), nop2, sizeof(nop2));
    if (const Address uv_time_snap = find_one("10 FA B8 BF B0 EE 61 0A 61 EE 20 0A EC F7 0E FF 74 E0"))
        add_toggle(toggles, uv_time_snap + 12, Ptr<const uint8_t>(uv_time_snap + 12).get(mem), nop2, sizeof(nop2));

    noire.mgr_ptr = mgr_ptr;
    noire.duration_vblank_rets = std::move(duration_vblank_rets);
    noire.real_fps_rets = std::move(real_fps_rets);
    noire.toggles = std::move(toggles);
    LOG_INFO("{}: Hyperdevotion Noire 60 fps with the vblank above 60 Hz (guest code fix at 0x{:08X}, {} toggles, {} duration vblanks, {} real fps)",
        module.module_name, vsync_fn + 10, noire.toggles.size(), noire.duration_vblank_rets.size(), noire.real_fps_rets.size());
}

// Soul Sacrifice Delta (efg) never waits for a vblank: its display callback only sets the framebuffer, and its main
// loop sleeps on a frame timer instead, created once at boot for 30 fps ({ u64 period = 1e6 / 30, ..., u64 units = 1e6,
// float dt } in microseconds). Gameplay steps by the time the timer measured between frames, so a faster vblank
// changed nothing and the game stayed at 30 fps. The main loop's call to the timer now goes through a hook that sets
// its period to 1/60 s while the vblank is above 60 Hz (and back to the game's own period otherwise). The code is found
// by its instructions alone, so every region's build of the same code gets the fix (checked on the US 1.30, PCSA00152).
struct {
    Address holder = 0; // global pointer to the holder of the frame timer
    Address timer = 0; // the frame timer game_period belongs to
    uint32_t game_period = 0; // its own period, in microseconds
    std::atomic<bool> fast{ false };
} soul_sacrifice;

void find_soul_sacrifice_frame_rate(EmuEnvState &emuenv, const SceKernelModuleInfo &module) {
    soul_sacrifice.holder = 0;
    soul_sacrifice.timer = 0;
    soul_sacrifice.game_period = 0;
    soul_sacrifice.fast.store(false, std::memory_order_relaxed);

    MemState &mem = emuenv.mem;
    const auto find_one = [&](std::string_view pattern) {
        const std::vector<Address> sites = find_code(mem, module, parse_bytes(pattern));
        return sites.size() == 1 ? sites.front() : 0;
    };
    // Main loop: movw/movt r0,holder; ldr r0,[r0]; bl wait; adds r7,r1,#0; adds r6,r0,#0; movs r1,#0; movs r0,#0;
    // cmp r7,r1; it eq; cmpeq r6,r0 (then sceKernelDelayThread(r6) while the wait is not over)
    const Address loop = find_one("?? ?? ?? ?? ?? ?? ?? ?? 00 68 ?? ?? ?? ?? 0F 1C 06 1C 00 21 00 20 8F 42 08 BF 86 42");
    // The frame timer's wait: push.w {r4-r8,sl,fp,lr}; vpush {s16,s17}; sub sp,#16; mov r8,r0;
    // blx sceKernelGetProcessTimeWide; ldrd r2,r3,[r8,#32] (the units)
    const Address wait = find_one("2D E9 F0 4D 2D ED 02 8A 84 B0 80 46 ?? ?? ?? ?? D8 E9 08 23");
    if (!loop || !wait || !is_mov(mem, loop, 0xF240, 0) || !is_mov(mem, loop + 4, 0xF2C0, 0))
        return;
    // The loop calls the wait through push {r4,lr}; ldr r0,[r0]; bl wait; pop {r4,pc}
    const Address wrapper = call_target(mem, loop + 10);
    constexpr uint16_t wrapper_head[] = { 0xB510, 0x6800 };
    constexpr uint16_t wrapper_tail = 0xBD10;
    if (!is_valid_addr_range_size(mem, wrapper, 10)
        || std::memcmp(Ptr<const uint8_t>(wrapper).get(mem), wrapper_head, sizeof(wrapper_head)) != 0
        || *Ptr<const uint16_t>(wrapper + 8).get(mem) != wrapper_tail || call_target(mem, wrapper + 4) != wait)
        return;
    const Address holder = mov_value(mem, loop, loop + 4);
    if (!is_valid_addr_range_size(mem, holder, sizeof(Address)))
        return;

    const Address stub = create_hle_stub(mem, 0x55DE1A11, "soulSacrificeFrameTimer");
    if (!stub)
        return;
    // movw/movt ip,stub; blx ip (r0 = the frame timer); bl wait
    const auto call = branch_code(stub, true);
    const auto call_wait = thumb_bl(loop + 10, wait);
    const uint16_t hook[] = { call[0], call[1], call[2], call[3], call[4], call_wait[0], call_wait[1] };
    if (!write_guest_code(mem, loop, hook, sizeof(hook)))
        return;

    soul_sacrifice.holder = holder;
    LOG_INFO("{}: Soul Sacrifice Delta 60 fps with the vblank above 60 Hz (guest code fix at 0x{:08X})", module.module_name, loop);
}

// Accel World vs. Sword Art Online (rek_psp2_release, ARM code) steps its game with the measured frame time: the
// per-frame driver times update + render with sceKernelGetProcessTimeWide and passes the (smoothed) time of the
// previous frame as dt to every subsystem, whose per-30-fps-frame data is scaled by dt * 30. But it clamps that
// frame time to [1/30, 1/15] s (two floats it loads by address), so with the display callback's two vblanks at
// 120 Hz every 1/60 s frame still advanced the game by 1/30 s: twice the speed. The clamp now reads its minimum
// from a variable that a hook at the top of the driver (in place of its load of the input manager pointer) sets
// to one frame of the vblank (2 vblanks: 1/60 s at 120 Hz) when the vblank is above 60 Hz, and back to 1/30 s
// otherwise. Found by its instructions alone, for every region's build (checked on the EU 1.00, PCSB01101).
struct {
    Address input = 0; // global pointer the driver loaded into r0 for its input update
    Address min_frame = 0; // guest float the frame-time clamp reads its minimum from
    std::atomic<bool> fast{ false };
} aw_sao;

void find_aw_sao_frame_rate(EmuEnvState &emuenv, const SceKernelModuleInfo &module) {
    aw_sao.input = 0;
    aw_sao.min_frame = 0;
    aw_sao.fast.store(false, std::memory_order_relaxed);

    MemState &mem = emuenv.mem;
    const auto find_one = [&](std::string_view pattern) {
        const std::vector<Address> sites = find_code(mem, module, parse_bytes(pattern));
        return sites.size() == 1 ? sites.front() : 0;
    };
    // Per-frame driver: push {r4,r6,r7,lr}; vpush {s16-s19}; movw/movt r1,..; ldr r1,[r1]; mov r4,r0; mov r0,r1; bl ..;
    // movw/movt r0,input; ldr r0,[r0]; bl input_update; movw/movt r0,..; ldr r0,[r0]; ldr r0,[r0]; bl ..;
    // blx GetProcessTimeWide; ldrd r2,r3,[r4,#frame_time]
    const Address frame = find_one(
        "D0 40 2D E9 04 8A 2D ED ?? ?? ?? E3 ?? ?? ?? E3 00 10 91 E5 00 40 A0 E1 01 00 A0 E1 ?? ?? ?? EB "
        "?? ?? ?? E3 ?? ?? ?? E3 00 00 90 E5 ?? ?? ?? EB ?? ?? ?? E3 ?? ?? ?? E3 00 00 90 E5 00 00 90 E5 ?? ?? ?? EB "
        "?? ?? ?? ?? ?? 20 C4 E1");
    // Its frame-time clamp: movw r0,max; vstr s18,[r4,#dt]; movt r0,max; vldr s1,[r0]; movw/movt r0,min; vldr s2,[r0];
    // vcmp.f32 s0,s1; vmrs; vcmp.f32 s0,s2; vmovgt.f32 s0,s1; vmrs; mov r0,#0; vmovlt.f32 s0,s2
    const Address clamp = find_one(
        "?? ?? ?? E3 ?? 9A 84 ED ?? ?? ?? E3 00 0A D0 ED ?? ?? ?? E3 ?? ?? ?? E3 00 1A 90 ED "
        "60 0A B4 EE 10 FA F1 EE 41 0A B4 EE 60 0A B0 CE 10 FA F1 EE 00 00 A0 E3 41 0A B0 BE");
    if (!frame || !clamp || clamp <= frame || clamp - frame > 0x1000)
        return;

    const Address hook = frame + 32;
    constexpr uint32_t ldr_r0_r0 = 0xE5900000u; // ldr r0,[r0]
    if (!is_arm_mov(mem, hook, false, 0) || !is_arm_mov(mem, hook + 4, true, 0)
        || *Ptr<const uint32_t>(hook + 8).get(mem) != ldr_r0_r0
        || !is_arm_mov(mem, clamp, false, 0) || !is_arm_mov(mem, clamp + 8, true, 0)
        || !is_arm_mov(mem, clamp + 16, false, 0) || !is_arm_mov(mem, clamp + 20, true, 0))
        return;
    const Address input = arm_mov_value(mem, hook, hook + 4);
    const Address max_frame = arm_mov_value(mem, clamp, clamp + 8);
    const Address min_frame = arm_mov_value(mem, clamp + 16, clamp + 20);
    if (!is_valid_addr_range_size(mem, input, sizeof(Address))
        || !is_valid_addr_range_size(mem, max_frame, sizeof(uint32_t))
        || !is_valid_addr_range_size(mem, min_frame, sizeof(uint32_t))
        || *Ptr<const uint32_t>(max_frame).get(mem) != float_bits(1.f / 15.f)
        || *Ptr<const uint32_t>(min_frame).get(mem) != float_bits(1.f / 30.f))
        return;

    const Address stub = create_hle_stub(mem, 0x3A7E5B11, "awSaoSyncRate");
    const Address variable = stub ? alloc(mem, sizeof(float), "awSaoMinFrameTime") : 0;
    if (!variable)
        return;
    *Ptr<float>(variable).get(mem) = 1.f / 30.f;
    const std::array<uint32_t, 2> load = { arm_mov(false, 0, variable & 0xFFFF), arm_mov(true, 0, variable >> 16) };
    const auto call = arm_call_code(stub);
    if (!write_guest_code(mem, clamp + 16, load.data(), sizeof(load)) || !write_guest_code(mem, hook, call.data(), sizeof(call)))
        return;

    aw_sao.input = input;
    aw_sao.min_frame = variable;
    LOG_INFO("{}: Accel World vs. Sword Art Online 60 fps with the vblank above 60 Hz (guest code fix at 0x{:08X}, 0x{:08X})",
        module.module_name, hook, clamp + 16);
}

// One Piece: Unlimited World Red (OPU3) counts its time in 60 Hz ticks: the frame's tick count (2 on the Vita, set
// once at boot and read through two getters at some 1800 call sites) scales its timers, movement, animation and
// effects, and its GXM display callback waits until the display interval (also 2) of vblanks has gone by since the
// last frame, skipping a render after a late one. The engine has a 60 fps mode (1 tick, interval 1, which its own
// code checks for), but the callback counts each sceDisplayWaitVblankStart as one vblank, so a 120 Hz vblank alone
// ran the game at 40 to 60 fps, up to twice as fast. Its waits are replaced with an HLE that counts 60 Hz vcounts,
// as on the console whatever the vblank rate, and a hook at the top of the main loop's frame switches the tick
// count, the interval, the tick dt and the few values cached from the tick count between the game's 30 fps and
// 60 fps following active_vblank_rate.
struct {
    Address ticks = 0; // uint32_t 60 Hz ticks per frame (2)
    Address tick_dt = 0; // float ticks / 60
    Address interval = 0; // int32_t vblanks the display callback waits for a frame (2)
    Address last_vcount = 0; // int32_t sceDisplayGetVcount at the end of the last frame
    Address skip_on = 0; // uint8_t frame skip on
    Address extra = 0; // int32_t vblanks added to the next wait after a late frame
    Address skip_count = 0; // int32_t renders to skip
    Address frame_flag = 0; // the global the hooked frame function loaded first
    std::vector<Address> cached; // floats the game computed from the tick count once (k * ticks)
    uint32_t game_ticks = 0; // the game's own tick count and interval, read at its first frame
    uint32_t game_interval = 0;
    bool fast = false;
} one_piece_uwr;

void find_one_piece_uwr_frame_rate(EmuEnvState &emuenv, const SceKernelModuleInfo &module) {
    one_piece_uwr = {};
    MemState &mem = emuenv.mem;
    const auto find_one = [&](std::string_view pattern) {
        const std::vector<Address> sites = find_code(mem, module, parse_bytes(pattern));
        return sites.size() == 1 ? sites.front() : 0;
    };
    const auto halfword = [&mem](Address address) { return *Ptr<const uint16_t>(address).get(mem); };

    // GXM display callback, after add r0,sp,#8; movs r1,#1; blx sceDisplaySetFrameBuf: blx sceDisplayWaitVblankStart;
    // blx sceDisplayGetVcount; diff = vcount - last_vcount (+0x10000 below 0); if (skip_on && interval < diff)
    // { skip_count = 1; extra = 2 } else extra = 0; while (diff < interval + old extra) { blx WaitVblankStart; diff++ }
    // last_vcount = blx sceDisplayGetVcount (the frame counter and the time stamps follow at +158)
    const Address disp = find_one(
        "02 A8 01 21 ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 0D 68 ?? ?? ?? ?? 45 1B 00 2D ?? ?? ?? ?? 07 DA "
        "?? ?? ?? ?? ?? ?? ?? ?? 09 68 45 1A 15 F5 80 35 ?? ?? ?? ?? ?? ?? ?? ?? 00 78 ?? ?? ?? ?? ?? ?? ?? ?? 0E 68 78 B1 20 68 A8 42 0C DA "
        "?? ?? ?? ?? ?? ?? ?? ?? 01 21 01 60 ?? ?? ?? ?? ?? ?? ?? ?? 02 21 01 60 05 E0 ?? ?? ?? ?? ?? ?? ?? ?? 00 21 01 60 "
        "20 68 80 19 85 42 06 DA ?? ?? ?? ?? 20 68 01 35 80 19 85 42 F8 DB ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 08 60");
    // The tick count setter (called once at boot, with 2): vmov s0,r0; movs r1,#0; movt r1,#0x4270 (60.0f); vmov s1,r1;
    // movw r1,ticks; vcvt.f32.u32 s0,s0; movt r1,ticks; str r0,[r1]; movw/movt r0,tick_dt; vdiv.f32 s0,s0,s1; vstr s0,[r0]; bx lr
    const Address setter = find_one(
        "00 EE 10 0A 00 21 C4 F2 70 21 00 EE 90 1A ?? ?? ?? ?? B8 EE 40 0A ?? ?? ?? ?? 08 60 ?? ?? ?? ?? ?? ?? ?? ?? 80 EE 20 0A 80 ED 00 0A 70 47");
    // The main loop's frame: push {r4,lr}; movw/movt r0,flag; ldr r0,[r0]; cbz r0,+2; bl ..; bl run_tasks; bl get_ticks;
    // bl count_down; pop {r4,pc}
    const Address frame = find_one("10 B5 ?? ?? ?? ?? ?? ?? ?? ?? 00 68 08 B1 ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? 10 BD");
    if (!disp || !setter || !frame
        || !is_mov(mem, disp + 16, 0xF240, 1) || !is_mov(mem, disp + 20, 0xF2C0, 1) || !is_mov(mem, disp + 26, 0xF240, 4)
        || !is_mov(mem, disp + 34, 0xF2C0, 4) || !is_mov(mem, disp + 56, 0xF240, 0) || !is_mov(mem, disp + 60, 0xF2C0, 0)
        || !is_mov(mem, disp + 66, 0xF240, 1) || !is_mov(mem, disp + 70, 0xF2C0, 1) || !is_mov(mem, disp + 84, 0xF240, 0)
        || !is_mov(mem, disp + 88, 0xF2C0, 0) || !is_mov(mem, setter + 14, 0xF240, 1) || !is_mov(mem, setter + 22, 0xF2C0, 1)
        || !is_mov(mem, setter + 28, 0xF240, 0) || !is_mov(mem, setter + 32, 0xF2C0, 0) || !is_mov(mem, frame + 2, 0xF240, 0)
        || !is_mov(mem, frame + 6, 0xF2C0, 0))
        return;
    const Address ticks = mov_value(mem, setter + 14, setter + 22);
    const Address tick_dt = mov_value(mem, setter + 28, setter + 32);

    // The tick count's getters (movw/movt r0,ticks; ldr r0,[r0]; bx lr); the frame calls one
    std::vector<Address> getters;
    for (const Address site : find_code(mem, module, parse_bytes("?? ?? ?? ?? ?? ?? ?? ?? 00 68 70 47"))) {
        if (is_mov(mem, site, 0xF240, 0) && is_mov(mem, site + 4, 0xF2C0, 0) && mov_value(mem, site, site + 4) == ticks)
            getters.push_back(site);
    }
    const auto is_getter_call = [&](Address address) {
        return (halfword(address) & 0xF800) == 0xF000 && (halfword(address + 2) & 0xD000) == 0xD000
            && std::ranges::find(getters, call_target(mem, address)) != getters.end();
    };
    if (!is_getter_call(frame + 22))
        return;

    // Values the game computes once from the tick count and keeps (k * ticks, rescaled when the tick count changes):
    // bl get_ticks; vmov s0,r0; ...; vcvt.f32.u32 s0,s0; [vmul.f32 or vdiv.f32 s0,s0,s1]; ...; vstr s0,[rA] with rA a
    // movw/movt address, all before the next branch or call
    const auto writes_s0 = [](uint16_t h0, uint16_t h1) {
        if ((h0 & 0xFFF0) == 0xEE00 && (h1 & 0x0F7F) == 0x0A10) // vmov sN,rT
            return ((h0 & 0xF) << 1 | (h1 >> 7 & 1)) == 0;
        if ((h0 & 0xFF00) == 0xEE00 && (h1 & 0x0F10) == 0x0A00) // single-precision data processing
            return ((h1 >> 12 & 0xF) << 1 | (h0 >> 6 & 1)) == 0;
        if ((h0 & 0xFF30) == 0xED10 && (h1 & 0x0F00) == 0x0A00) // vldr sD
            return ((h1 >> 12 & 0xF) << 1 | (h0 >> 6 & 1)) == 0;
        return false;
    };
    std::vector<Address> cached;
    for (const SceKernelSegmentInfo &segment : module.segments) {
        if ((segment.perms & 1) == 0 || !segment.vaddr || segment.memsz < 16)
            continue;
        const Address seg_end = segment.vaddr.address() + segment.memsz;
        for (Address addr = segment.vaddr.address(); addr + 52 <= seg_end; addr += 2) {
            if (!is_getter_call(addr) || halfword(addr + 4) != 0xEE00 || halfword(addr + 6) != 0x0A10) // vmov s0,r0
                continue;
            std::array<Address, 16> low{};
            std::array<Address, 16> full{};
            bool converted = false;
            for (Address at = addr + 8; at < addr + 48;) {
                const uint16_t h0 = halfword(at);
                const uint16_t h1 = halfword(at + 2);
                if ((h0 & 0xF800) < 0xE800) { // 16-bit: stop at a branch, bx, blx or pop {pc}
                    if ((h0 & 0xF000) == 0xD000 || (h0 & 0xF800) == 0xE000 || (h0 & 0xFF00) == 0x4700 || (h0 & 0xFF00) == 0xBD00)
                        break;
                    at += 2;
                    continue;
                }
                const uint32_t reg = h1 >> 8 & 0xF;
                if ((h0 & 0xF800) == 0xF000 && (h1 & 0x8000))
                    break; // a branch or a call
                if ((h0 & 0xFBF0) == 0xF240) {
                    low[reg] = at;
                    full[reg] = 0;
                } else if ((h0 & 0xFBF0) == 0xF2C0 && low[reg])
                    full[reg] = mov_value(mem, low[reg], at);
                else if (h0 == 0xEEB8 && h1 == 0x0A40) // vcvt.f32.u32 s0,s0
                    converted = true;
                else if ((h0 & 0xFFF0) == 0xED80 && h1 == 0x0A00) { // vstr s0,[rA]
                    const Address value = full[h0 & 0xF];
                    if (converted && value && value != tick_dt && std::ranges::find(cached, value) == cached.end())
                        cached.push_back(value);
                    break;
                } else if (!((h0 == 0xEE20 || h0 == 0xEE80) && h1 == 0x0A20) && writes_s0(h0, h1))
                    break; // s0 is no longer k * ticks
                at += 4;
            }
        }
    }

    const Address disp_stub = create_hle_stub(mem, 0x0E3D7A12, "onePieceUwrDisplayWait");
    const Address sync_stub = create_hle_stub(mem, 0x0E3D7A11, "onePieceUwrSyncRate");
    if (!disp_stub || !sync_stub)
        return;
    // the globals, read from the code before the hooks overwrite it (last_vcount's movw and the frame's movw/movt)
    one_piece_uwr.ticks = ticks;
    one_piece_uwr.tick_dt = tick_dt;
    one_piece_uwr.interval = mov_value(mem, disp + 26, disp + 34);
    one_piece_uwr.last_vcount = mov_value(mem, disp + 16, disp + 20);
    one_piece_uwr.skip_on = mov_value(mem, disp + 56, disp + 60);
    one_piece_uwr.extra = mov_value(mem, disp + 66, disp + 70);
    one_piece_uwr.skip_count = mov_value(mem, disp + 84, disp + 88);
    one_piece_uwr.frame_flag = mov_value(mem, frame + 2, frame + 6);
    one_piece_uwr.cached = std::move(cached);
    // The waits: the call, then b.n to the code after them; the frame's movw/movt r0,flag; ldr r0,[r0]: the call
    const Address hook = disp + 8;
    const Address resume = disp + 158;
    const auto disp_call = branch_code(disp_stub, true);
    const auto sync_call = branch_code(sync_stub, true);
    const uint16_t disp_code[] = { disp_call[0], disp_call[1], disp_call[2], disp_call[3], disp_call[4],
        static_cast<uint16_t>(0xE000 | ((resume - (hook + 14)) >> 1 & 0x7FF)) };
    if (!write_guest_code(mem, hook, disp_code, sizeof(disp_code)) || !write_guest_code(mem, frame + 2, sync_call.data(), sizeof(sync_call)))
        return;
    LOG_INFO("{}: One Piece: Unlimited World Red 60 fps with the vblank above 60 Hz (guest code fix at 0x{:08X}, 0x{:08X}, {} cached tick values)",
        module.module_name, hook, frame + 2, one_piece_uwr.cached.size());
}

// One Piece: Burning Blood (Op2) runs on J-Stars Victory VS+'s SpLib engine: its timers, 300-ticks/s counters, 1/fps
// steps and frame/second conversions scale from g_fps (SetFrameRate(30) at boot), and its main loop presents with
// graphics->EndFrame(2), so a 120 Hz vblank ran it at 60 fps and double speed. It gets J-Stars' frame sync (g_fps and
// SpEffect at 60, EndFrame paced to rate/60 vblanks, 1 logical 60 Hz vblank a frame from Present for the movie player)
// and 2D Flash UI gate, half steps for its two animation-track steppers and its crossfade, 1/60 s for five fixed 1/30 s
// steps, and a constant 30 at the GetFrameRateFloat calls that turn 30 fps frame counts from its data into seconds.
// Found by its instructions alone, for every region's build (checked on the EU 1.00, PCSB00893).
void find_one_piece_bb_frame_rate(EmuEnvState &emuenv, const SceKernelModuleInfo &module) {
    MemState &mem = emuenv.mem;
    const auto find_one = [&](std::string_view pattern) {
        const std::vector<Address> sites = find_code(mem, module, parse_bytes(pattern));
        return sites.size() == 1 ? sites.front() : 0;
    };
    const auto rd16 = [&mem](Address at) { return *Ptr<const uint16_t>(at).get(mem); };
    // The offset of a Thumb ldr/str rt,[rn,#imm5*4], or -1 for another instruction
    const auto word_offset = [](uint16_t ins, uint32_t rt, uint32_t rn) {
        return (ins & 0xF000) == 0x6000 && (ins & 0x3F) == ((rn << 3) | rt) ? static_cast<int>((ins >> 6 & 0x1F) * 4) : -1;
    };

    // SpLib SetFrameRate (+0), GetFrameRateFloat (+32), GetFrameRateInt (+46), as in J-Stars
    const Address fps_funcs = find_one(
        "00 EE 10 0A ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? B8 EE 40 0A ?? ?? ?? ?? 08 60 82 ED 00 0A 70 47 "
        "?? ?? ?? ?? ?? ?? ?? ?? 90 ED 00 0A 70 47 ?? ?? ?? ?? ?? ?? ?? ?? 00 68 70 47");
    // Present: sceGxmDisplayQueueAddEntry -> timestamp update -> return game_vblanks, as in J-Stars
    const Address present = find_one(
        "?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? ?? D2 E9 04 67 ?? ?? ?? ?? C2 E9 06 01 ?? ?? ?? ?? "
        "C2 E9 02 01 00 21 82 E8 C0 00 20 1C 19 60 05 9A");
    // Main loop frame end: ldr r1,[r4]; adds r0,r4,#0; ldr r1,[r1,#0x28]; blx r1; ldr r1,[r5]; adds r0,r5,#0;
    // ldr.w r2,[r1,#0xb0]; movs r1,#2; blx r2 (graphics->EndFrame(2))
    const Address main_end = find_one("21 68 20 1C 89 6A 88 47 29 68 28 1C D1 F8 B0 20 02 21 90 47");
    // Animation track steppers (64-byte and 28-byte tracks): vldr s1,[r4,#4] (cur); ...; vldr s0,[r4,#12] (step);
    // vmov.f32 s2,#0.5; vadd.f32 s0,s1,s0; vstr s0,[r4,#4]; vadd.f32 s0,s0,s2 (then floorf to snap to a key)
    const std::vector<Address> steps = find_code(mem, module, parse_bytes(
        "D4 ED 01 0A 00 21 ?? 69 00 2A ?? ?? C4 ED 02 0A 90 ED 07 8A ?? D0 94 ED 03 0A B6 EE 00 1A 30 EE 80 0A "
        "84 ED 01 0A 30 EE 01 0A"));
    // Animation controller update: if (blend > 0) blend = max(0, blend - rate), rate = 1 / crossfade frames:
    // vldr s0,[r4,#0x70]; vcmp.f32 s0,s1; vmrs; bgt; b; vmov.f32 s2,s1; vldr s1,[r4,#0x78]; vsub.f32 s1,s0,s1;
    // vmov.f32 s0,s2; vcmp.f32 s1,s0
    const Address blend = find_one(
        "94 ED 1C 0A B4 EE 60 0A F1 EE 10 FA 00 DC ?? E0 B0 EE 60 1A D4 ED 1E 0A 70 EE 60 0A B0 EE 41 0A F4 EE 40 0A");
    // FlashPlayer::Update: root->action (+0xf4) = 0; clear the actions of the clip list; root->Advance()
    const Address ui = find_one("10 B5 04 1C ?? 69 00 22 ?? 69 C1 F8 F4 20 ?? ?? ?? ?? ?? 69 01 68 C9 68 88 47 10 BD");
    // Flash clip gotoAndPlay from C++: ldr.w r2,[r0,#flags]; orrs r2,#4; str.w r1,[r0,#frame]; str.w r2,[r0,#flags]
    const Address ui_goto = find_one("D0 F8 ?? ?? 52 F0 04 02 C0 F8 ?? ?? C0 F8 ?? ?? 70 47");
    // SpEffect init: movw/movt r0,&speff; ...; fps = 30.0; vdiv 1/fps; str r0,[r4,#4]; ...; vstr s1,[r4,#1/fps]
    const Address speff_init = find_one(
        "?? ?? ?? ?? ?? ?? ?? ?? 01 68 00 24 26 1C 01 B1 0C 1C 00 20 B3 EE 0E 0A F7 EE 00 0A C4 F2 70 20 01 EE 10 0A "
        "00 20 C4 F2 F0 10 C0 EE 80 0A 60 60 81 EE 00 0A ?? ?? ?? ?? 20 18 C4 ED ?? 0A");
    // The one function that counts its own frames ([r4,#0x34]++) and turns them into seconds with 1/fps
    const Address counter_fn = find_one("10 B5 2D ED 02 8A 04 1C 60 6B 00 21 A2 68 01 30 00 EE 10 1A D2 ED ?? 0A 08 EE 10 0A 60 63");
    // Fixed 1/30 s steps (movw/movt #0x3d088889): a subsystem update, a timer countdown, a stepped call, a timer and a
    // per-second accumulator
    struct DtSite {
        const char *pattern;
        uint32_t movw_off;
        uint32_t movt_off;
    };
    // clang-format off
    constexpr DtSite dt_sites[] = {
        { "10 B5 04 1C D4 F8 ?? ?? ?? B1 48 F6 89 01 C3 F6 08 51 00 EE 10 1A ?? ?? ?? ?? 21 68 20 1C D1 F8 ?? ?? 88 47 10 BD", 10, 14 },
        { "85 ED ?? 0A 48 F6 89 00 C3 F6 08 50 00 EE 90 0A 00 20 00 EE 10 0A 38 EE 60 8A B4 EE 40 8A", 4, 8 },
        { "48 F6 89 00 C3 F6 08 50 00 EE 10 0A 0B F1 20 00 02 21 ?? ?? ?? ??", 0, 4 },
        { "03 28 03 D1 01 20 A8 62 00 20 ?? E0 48 F6 89 00 C3 F6 08 50 00 EE 90 0A 30 EE 20 0A ?? E7", 12, 16 },
        { "48 F6 89 00 9B ED ?? 0A C3 F6 08 50 00 EE 90 0A 20 EE 20 0A 3B EE 00 BA", 0, 8 },
    };
    // clang-format on
    std::vector<Address> dt_movts;
    for (const DtSite &site : dt_sites) {
        const Address s = find_one(site.pattern);
        if (s && is_mov(mem, s + site.movw_off, 0xF240, mov_reg(mem, s + site.movw_off))
            && is_mov(mem, s + site.movt_off, 0xF2C0, mov_reg(mem, s + site.movw_off))
            && mov_value(mem, s + site.movw_off, s + site.movt_off) == 0x3D088889u)
            dt_movts.push_back(s + site.movt_off);
    }
    if (!fps_funcs || !present || !main_end || steps.size() != 2 || !blend || !ui || !ui_goto || !speff_init || !counter_fn
        || dt_movts.size() != std::size(dt_sites))
        return;

    const Address get_fps_flt = fps_funcs + 32;
    const Address get_fps_int = fps_funcs + 46;
    if (!is_mov(mem, fps_funcs + 4, 0xF240, 1) || !is_mov(mem, fps_funcs + 12, 0xF2C0, 1)
        || !is_mov(mem, fps_funcs + 8, 0xF240, 2) || !is_mov(mem, fps_funcs + 20, 0xF2C0, 2)
        || !is_mov(mem, get_fps_flt, 0xF240, 0) || !is_mov(mem, get_fps_flt + 4, 0xF2C0, 0)
        || !is_mov(mem, get_fps_int, 0xF240, 0) || !is_mov(mem, get_fps_int + 4, 0xF2C0, 0)
        || !is_mov(mem, present + 12, 0xF240, 2) || !is_mov(mem, present + 16, 0xF2C0, 2)
        || !is_mov(mem, present + 24, 0xF240, 3) || !is_mov(mem, present + 32, 0xF2C0, 3)
        || !is_mov(mem, speff_init, 0xF240, 0) || !is_mov(mem, speff_init + 4, 0xF2C0, 0))
        return;
    const Address fps_float = mov_value(mem, get_fps_flt, get_fps_flt + 4);
    const Address fps_int = mov_value(mem, get_fps_int, get_fps_int + 4);
    const Address time_state = mov_value(mem, present + 12, present + 16);
    const Address vblank_cnt = mov_value(mem, present + 24, present + 32);
    const Address speff_ptr = mov_value(mem, speff_init, speff_init + 4);
    if (mov_value(mem, fps_funcs + 8, fps_funcs + 20) != fps_float || mov_value(mem, fps_funcs + 4, fps_funcs + 12) != fps_int
        || !is_valid_addr_range_size(mem, fps_float, sizeof(float)) || !is_valid_addr_range_size(mem, fps_int, sizeof(uint32_t))
        || !is_valid_addr_range_size(mem, time_state, 32) || !is_valid_addr_range_size(mem, vblank_cnt, sizeof(uint32_t))
        || !is_valid_addr_range_size(mem, speff_ptr, sizeof(Address))
        || (rd16(speff_init + 60) & 0xFF) != 2) // SpEffect { fps at +4, 1/fps at +8 }, as in J-Stars
        return;

    // The Flash structures J-Stars' UI gate reads: the player's root clip and clip list (read here), the clip list's
    // array and count (+8, +12), a clip's flags and actions (+0xec, +0xf4)
    const int ui_root = word_offset(rd16(ui + 4), 1, 4);
    const Address clear_list = call_target(mem, ui + 14);
    const std::vector<int> clear_pattern = parse_bytes("01 1C ?? 68 ?? B1 ?? 68 00 22 ?? B1 13 1C D0 F8 00 C0 BC F1 00 0F 01 D0 CC F8 ?? 30");
    if (ui_root < 0 || word_offset(rd16(ui + 8), 0, 4) != ui_root + 4 || word_offset(rd16(ui + 18), 0, 4) != ui_root
        || !is_valid_addr_range_size(mem, clear_list, clear_pattern.size())
        || !std::equal(clear_pattern.begin(), clear_pattern.end(), Ptr<const uint8_t>(clear_list).get(mem),
            [](int expected, uint8_t byte) { return expected < 0 || byte == expected; })
        || word_offset(rd16(clear_list + 2), 0, 1) != 8 || word_offset(rd16(clear_list + 6), 1, 1) != 12
        || (rd16(clear_list + 26) & 0xFFFu) != 0xF4 || rd16(ui_goto + 2) != 0x20EC || rd16(ui_goto + 14) != 0x20EC)
        return;

    // GetFrameRateFloat callers that turn frame counts from the game's data (authored for 30 fps) into seconds keep 30:
    // vdiv by the frame rate next to an int -> float conversion (frames * (1 / fps)), or 1 / fps (or 60 / fps) times
    // the frame count in s16. Not the function that counts its own frames, nor ms / (1000 / fps) frame counts.
    Address counter_end = 0;
    for (const Address end : find_code(mem, module, parse_bytes("BD EC 02 8A 10 BD"))) {
        if (end > counter_fn && end < counter_fn + 0x200 && (!counter_end || end < counter_end))
            counter_end = end;
    }
    std::vector<Address> fixed30;
    for (const SceKernelSegmentInfo &segment : module.segments) {
        if ((segment.perms & 1) == 0 || !segment.vaddr || segment.memsz < 40)
            continue;
        const Address seg_start = segment.vaddr.address();
        const Address seg_end = seg_start + segment.memsz - 40;
        for (Address addr = seg_start; addr <= seg_end; addr += 2) {
            const uint16_t h0 = rd16(addr), h1 = rd16(addr + 2);
            if ((h0 & 0xF800) != 0xF000 || (h1 & 0xD000) != 0xD000 || call_target(mem, addr) != get_fps_flt)
                continue;
            // the second call of (20.0f * fps) * (1.0f / fps), and the frame counter
            if ((addr >= seg_start + 12 && (rd16(addr - 12) & 0xF800) == 0xF000 && (rd16(addr - 10) & 0xD000) == 0xD000
                    && call_target(mem, addr - 12) == get_fps_flt)
                || (addr >= counter_fn && addr < counter_end))
                continue;
            bool vdiv = false, vdiv_s1 = false, int_to_float = false, vmul_s16 = false, ms = false;
            for (Address i = 4; i <= 34; i += 2) {
                const uint16_t a = rd16(addr + i), b = rd16(addr + i + 2);
                if ((a & 0xFFB0) == 0xEE80 && (b & 0x0F7F) == 0x0A00) // vdiv.f32 sd,sn,s0
                    vdiv = true;
                if (a == 0xEE80 && b == 0x0A80) // vdiv.f32 s0,s1,s0
                    vdiv_s1 = true;
                if ((a & 0xFFBF) == 0xEEB8 && (b & 0x0F50) == 0x0A40) // vcvt.f32.s32/u32
                    int_to_float = true;
                if (a == 0xEE28 && b == 0x0A00) // vmul.f32 s0,s16,s0
                    vmul_s16 = true;
                if ((a & 0xFBF0) == 0xF2C0 && (b & 0x8000) == 0
                    && ((a & 0xFu) << 12 | (a >> 10 & 1u) << 11 | (b >> 12 & 7u) << 8 | (b & 0xFFu)) == 0x447Au) // movt #1000.0
                    ms = true;
            }
            if (!ms && ((vdiv && int_to_float) || (vdiv_s1 && vmul_s16)))
                fixed30.push_back(addr);
        }
    }
    if (!counter_end || fixed30.empty())
        return;

    std::vector<TogglePatch> toggles;
    const auto add_toggle = [&](Address at, const void *slow_bytes, const void *fast_bytes, uint8_t size) {
        TogglePatch patch{ .at = at, .size = size };
        std::memcpy(patch.slow.data(), slow_bytes, size);
        std::memcpy(patch.fast.data(), fast_bytes, size);
        toggles.push_back(patch);
    };
    // Animation track steppers: cur += step * 0.5f at 60 fps (reuses s2 = 0.5f, as in J-Stars)
    constexpr uint16_t half_step[] = {
        0xEE40, 0x0A01, // vmla.f32 s1, s0, s2
        0xEDC4, 0x0A01, // vstr s1, [r4, #4]
        0xEE30, 0x0A81, // vadd.f32 s0, s1, s2
    };
    for (const Address step : steps)
        add_toggle(step + 30, Ptr<const uint8_t>(step + 30).get(mem), half_step, sizeof(half_step));
    // Animation crossfade, rewritten: blend = max(0, blend - rate * scale), scale 1.0f (0.5f at 60 fps)
    uint16_t blend_code[8];
    std::memcpy(blend_code, Ptr<const uint8_t>(blend + 20).get(mem), 4); // vldr s1,[r4,#rate]
    blend_code[2] = 0xEEB7; // vmov.f32 s2, #1.0 (toggled to #0.5 at 60 fps)
    blend_code[3] = 0x1A00;
    blend_code[4] = 0xEE00; // vmls.f32 s0, s1, s2
    blend_code[5] = 0x0AC1;
    blend_code[6] = 0xEE70; // vsub.f32 s1, s1, s1 (the 0 the max compares with)
    blend_code[7] = 0x0AE0;
    constexpr uint16_t blend_1[] = { 0xEEB7, 0x1A00 };
    constexpr uint16_t blend_half[] = { 0xEEB6, 0x1A00 };
    add_toggle(blend + 20, blend_1, blend_half, sizeof(blend_1));
    // The fixed 1/30 s steps: 1/60 s
    for (const Address at : dt_movts) {
        const auto slow = thumb_mov(0xF2C0, mov_reg(mem, at), 0x3D08u);
        const auto fast = thumb_mov(0xF2C0, mov_reg(mem, at), 0x3C88u);
        add_toggle(at, slow.data(), fast.data(), sizeof(slow));
    }
    // The callers that keep 30: bl GetFrameRateFloat -> vmov.f32 s0, #30.0 at 60 fps (g_fps itself becomes 60)
    constexpr uint16_t thirty[] = { 0xEEB3, 0x0A0E };
    for (const Address call : fixed30)
        add_toggle(call, Ptr<const uint8_t>(call).get(mem), thirty, sizeof(thirty));

    const Address sync_stub = create_hle_stub(mem, 0x7B3E9A14, "jstarsSyncFrame");
    const Address ui_stub = create_hle_stub(mem, 0x7B3E9A15, "jstarsUiStepFlags");
    if (!sync_stub || !ui_stub)
        return;
    jstars_reset("One Piece: Burning Blood", static_cast<uint32_t>(ui_root));
    jstars.fps_float = fps_float;
    jstars.fps_int = fps_int;
    jstars.speff_ptr = speff_ptr;
    jstars.time_state = time_state;
    jstars.vblank_cnt = vblank_cnt;
    jstars.main_vblanks_at = main_end + 16;
    jstars.toggles = std::move(toggles);

    // FlashPlayer::Update: the gate decides (r0 = the root clip to advance, or 0), as in J-Stars
    const auto ui_call = branch_code(ui_stub, true);
    const std::array<uint16_t, 11> ui_patch = {
        ui_call[0], ui_call[1], ui_call[2], ui_call[3], ui_call[4],
        0xB120, // cbz r0, +8 (pop {r4, pc})
        0x6801, // ldr r1, [r0, #0]
        0x68C9, // ldr r1, [r1, #12]
        0x4788, // blx r1
        0xBF00, // nop
        0xBF00, // nop
    };
    // Present, as in J-Stars (last: until it runs, nothing switches)
    const auto sync_call = branch_code(sync_stub, true);
    const std::array<uint16_t, 7> present_patch = {
        0x1C22, // adds r2, r4, #0 (game_vblanks)
        sync_call[0], sync_call[1], sync_call[2], sync_call[3], sync_call[4],
        0xE00B, // b.n +22 (to the canary check)
    };
    if (!write_guest_code(mem, blend + 16, blend_code, sizeof(blend_code)) || !write_guest_code(mem, ui + 4, ui_patch.data(), sizeof(ui_patch))
        || !write_guest_code(mem, present + 12, present_patch.data(), sizeof(present_patch)))
        return;
    LOG_INFO("{}: One Piece: Burning Blood 60 fps with the vblank above 60 Hz (guest code fix at 0x{:08X}, {} toggle patches, {} calls keep 30 fps)",
        module.module_name, present + 12, jstars.toggles.size(), fixed30.size());
}

} // namespace

EXPORT(Address, epicMickeyPhysicsWorld) {
    MemState &mem = emuenv.mem;
    if (!epic_mickey.game_world || !is_valid_addr_range_size(mem, epic_mickey.game_world, sizeof(Address)))
        return 0;
    const Address world = *Ptr<const Address>(epic_mickey.game_world).get(mem);
    if (!world || !is_valid_addr_range_size(mem, world + epic_mickey.physics_off, sizeof(Address)))
        return 0;
    const Address physics = *Ptr<const Address>(world + epic_mickey.physics_off).get(mem);
    if (!physics || !is_valid_addr_range_size(mem, physics + epic_mickey.step_off, sizeof(float)))
        return physics;

    const bool fast = emuenv.display.vblank_rate > 60;
    const float step = fast ? 1.f / 60.f : 1.f / 30.f;
    float scale = 1.f;
    if (epic_mickey.time_scale && is_valid_addr_range_size(mem, epic_mickey.time_scale, sizeof(float))) {
        const float current = *Ptr<const float>(epic_mickey.time_scale).get(mem);
        if (current > 0.f && std::isfinite(current))
            scale = current;
    }
    *Ptr<float>(physics + epic_mickey.step_off).get(mem) = scale * step;
    if (epic_mickey.fixed_fps && is_valid_addr_range_size(mem, epic_mickey.fixed_fps, sizeof(uint32_t))) {
        uint32_t &fps = *Ptr<uint32_t>(epic_mickey.fixed_fps).get(mem);
        if (fps == 30u || fps == 60u)
            fps = fast ? 60u : 30u;
    }
    if (epic_mickey.spring_step && is_valid_addr_range_size(mem, epic_mickey.spring_step, sizeof(float)))
        *Ptr<float>(epic_mickey.spring_step).get(mem) = step;
    return physics;
}

EXPORT(void, epicMickeySetMaxFrameRate, Address app) {
    if (!app || !is_valid_addr_range_size(emuenv.mem, app + epic_mickey.min_period, sizeof(float)))
        return;
    epic_mickey.app = app;
    const bool fast = emuenv.display.vblank_rate > 60;
    *Ptr<float>(app + epic_mickey.min_period).get(emuenv.mem) = fast ? 1.f / 60.f : 1.f / 30.f;
    LOG_INFO("Disney Epic Mickey 2: {} fps", fast ? 60 : 30);
}

EXPORT(void, gravityRushSyncRate) {
    MemState &mem = emuenv.mem;
    *Ptr<uint8_t>(gravity_rush.flag).get(mem) = 0;
    const bool fast = emuenv.display.active_vblank_rate.load(std::memory_order_relaxed) > 60;
    if (fast == gravity_rush.fast)
        return;
    gravity_rush.fast = fast;
    *Ptr<float>(gravity_rush.dt).get(mem) = fast ? 1.f / 60.f : 1.f / 30.f;
    *Ptr<float>(gravity_rush.dt + 4).get(mem) = fast ? 60.f : 30.f;
    *Ptr<uint32_t>(gravity_rush.dt + 8).get(mem) = fast ? 1250u : 2500u;
    for (const TogglePatch &patch : gravity_rush.toggles)
        write_guest_code(mem, patch.at, (fast ? patch.fast : patch.slow).data(), patch.size);
    LOG_INFO("Gravity Rush: {} fps", fast ? 60 : 30);
}

EXPORT(void, gravityRushUiStep, Address anim) {
    if (!anim || !is_valid_addr_range_size(emuenv.mem, anim + 40, sizeof(double)))
        return;
    const float rate = *Ptr<const float>(anim + 8).get(emuenv.mem);
    *Ptr<double>(anim + 40).get(emuenv.mem) += static_cast<double>(gravity_rush.fast ? rate * 0.5f : rate);
}

EXPORT(int, jakFrameTicks, int ticks) {
    if (emuenv.display.vblank_rate <= 60)
        return ticks;
    const auto now = std::chrono::steady_clock::now();
    ticks = static_cast<int>(std::clamp<int64_t>((now - jak_counted + TICK_60HZ / 2) / TICK_60HZ, 1, 4)); // the game takes 4 at most
    jak_counted += ticks * TICK_60HZ;
    // After a load or a pause it goes on from now
    if (std::chrono::abs(now - jak_counted) > TICK_60HZ)
        jak_counted = now;
    return ticks;
}

EXPORT(int, ratchetHideNextTick) {
    const Address from = emuenv.kernel.get_thread(thread_id)->cpu->get_lr() & ~1u;
    if (from == ratchet.decides - 10) {
        ratchet.even = !ratchet.hidden;
    } else if (from == ratchet.decides) {
        const bool hide = *Ptr<const uint8_t>(ratchet.hide).get(emuenv.mem) != 0;
        const auto now = std::chrono::steady_clock::now();
        const auto late = now - ratchet.due;
        if (late > 4 * TICK_60HZ || late < -4 * TICK_60HZ)
            ratchet.due = now;
        // With a fast vblank every tick shows a picture, unless the game falls behind. Only an even tick can be hidden.
        ratchet.hidden = hide && (emuenv.display.vblank_rate <= 60 || (!ratchet.even && late > TICK_60HZ));
        ratchet.due += ratchet.hidden ? 2 * TICK_60HZ : TICK_60HZ;
        ratchet.even = false;
    }
    return ratchet.hidden;
}

EXPORT(uint32_t, deadNationSyncRate) {
    MemState &mem = emuenv.mem;
    const bool fast = emuenv.display.active_vblank_rate.load(std::memory_order_relaxed) > 60;
    if (fast != dead_nation.fast) {
        dead_nation.fast = fast;
        for (const TogglePatch &patch : dead_nation.toggles)
            write_guest_code(mem, patch.at, (fast ? patch.fast : patch.slow).data(), patch.size);
        LOG_INFO("Dead Nation: {} fps", fast ? 60 : 30);
    }
    if (dead_nation.tc_ptr && is_valid_addr_range_size(mem, dead_nation.tc_ptr, sizeof(Address))) {
        const Address tc = *Ptr<const Address>(dead_nation.tc_ptr).get(mem);
        if (tc && is_valid_addr_range_size(mem, tc + 4, 4 * sizeof(float))) {
            const float target_fps = fast ? 60.f : 30.f;
            float *const fields = Ptr<float>(tc + 4).get(mem);
            if ((fields[0] == 30.f || fields[0] == 60.f) && fields[0] != target_fps) {
                const float target_dt = 1.f / target_fps;
                fields[0] = target_fps;
                fields[1] = target_dt;
                fields[2] = target_fps;
                fields[3] = target_dt;
            }
        }
    }
    return is_valid_addr_range_size(mem, dead_nation.flag, 1) ? *Ptr<const uint8_t>(dead_nation.flag).get(mem) : 0u;
}

EXPORT(uint32_t, senranKaguraPresentMode) {
    const uint32_t mode = is_valid_addr_range_size(emuenv.mem, senran_kagura.mode, sizeof(uint32_t))
        ? *Ptr<const uint32_t>(senran_kagura.mode).get(emuenv.mem)
        : 1u;
    const bool fast = emuenv.display.active_vblank_rate.load(std::memory_order_relaxed) > 60;
    if (fast != senran_kagura.fast) {
        senran_kagura.fast = fast;
        LOG_INFO("Senran Kagura: Estival Versus: {} fps", fast ? 60 : 30);
    }
    return (fast && mode == 1u) ? 0u : mode;
}

EXPORT(uint32_t, senranKaguraSvSyncRate) {
    MemState &mem = emuenv.mem;
    const uint8_t use_real_dt = is_valid_addr_range_size(mem, senran_kagura_sv.use_real_dt, 1)
        ? *Ptr<const uint8_t>(senran_kagura_sv.use_real_dt).get(mem)
        : 1u;
    const bool want_60 = emuenv.display.active_vblank_rate.load(std::memory_order_relaxed) > 60;
    const bool fast = want_60 && use_real_dt != 0;
    if (fast != senran_kagura_sv.fast.load(std::memory_order_relaxed)) {
        senran_kagura_sv.fast.store(fast, std::memory_order_relaxed);
        if (senran_kagura_sv.fps_table && is_valid_addr_range_size(mem, senran_kagura_sv.fps_table + 4, sizeof(uint32_t)))
            *Ptr<uint32_t>(senran_kagura_sv.fps_table + 4).get(mem) = fast ? 60u : 30u;
        for (const TogglePatch &patch : senran_kagura_sv.toggles)
            write_guest_code(mem, patch.at, (fast ? patch.fast : patch.slow).data(), patch.size);
    }
    if (want_60 != senran_kagura_sv.logged_fast) {
        senran_kagura_sv.logged_fast = want_60;
        LOG_INFO("Senran Kagura: Shinovi Versus: {} fps", want_60 ? 60 : 30);
    }
    return use_real_dt;
}

EXPORT(uint32_t, senranKaguraSvDisplayMode) {
    MemState &mem = emuenv.mem;
    const uint32_t mode = is_valid_addr_range_size(mem, senran_kagura_sv.mode, sizeof(uint32_t))
        ? *Ptr<const uint32_t>(senran_kagura_sv.mode).get(mem)
        : 1u;
    const int rate = emuenv.display.active_vblank_rate.load(std::memory_order_relaxed);
    if (rate <= 60 || mode == 4u)
        return mode;
    const uint32_t v60 = static_cast<uint32_t>(std::max(1, rate / 60));
    if (mode == 0u)
        return v60 - 1u;
    if (mode == 1u)
        return (senran_kagura_sv.fast.load(std::memory_order_relaxed) ? v60 : v60 * 2u) - 1u;
    return mode;
}

EXPORT(uint32_t, senranKaguraSvGetMode) {
    MemState &mem = emuenv.mem;
    const uint32_t mode = is_valid_addr_range_size(mem, senran_kagura_sv.mode, sizeof(uint32_t))
        ? *Ptr<const uint32_t>(senran_kagura_sv.mode).get(mem)
        : 1u;
    return (senran_kagura_sv.fast.load(std::memory_order_relaxed) && mode == 1u) ? 0u : mode;
}

EXPORT(uint32_t, uppersSyncRate) {
    MemState &mem = emuenv.mem;
    const uint32_t interval = is_valid_addr_range_size(mem, uppers.interval, sizeof(uint32_t))
        ? *Ptr<const uint32_t>(uppers.interval).get(mem)
        : 2u;
    const int rate = emuenv.display.active_vblank_rate.load(std::memory_order_relaxed);
    const bool fast = rate > 60;
    if (fast != uppers.fast.load(std::memory_order_relaxed)) {
        uppers.fast.store(fast, std::memory_order_relaxed);
        for (const TogglePatch &patch : uppers.toggles)
            write_guest_code(mem, patch.at, (fast ? patch.fast : patch.slow).data(), patch.size);
        LOG_INFO("Uppers: {} fps", fast ? 60 : 30);
    }
    if (!fast)
        return interval;
    return std::max<uint32_t>(interval, static_cast<uint32_t>(rate / 60));
}

EXPORT(float, uppersGetSpeed) {
    float speed = is_valid_addr_range_size(emuenv.mem, uppers.speed, sizeof(float))
        ? *Ptr<const float>(uppers.speed).get(emuenv.mem)
        : 1.f;
    if (uppers.fast.load(std::memory_order_relaxed)) {
        const Address from = emuenv.kernel.get_thread(thread_id)->cpu->get_lr() & ~1u;
        if (from != uppers.char_tick_v88_ret)
            speed *= 0.5f;
    }
    return speed;
}

EXPORT(uint32_t, saoGetMinVblanks) {
    const uint32_t game_min = sao.game_min_vblanks.load(std::memory_order_relaxed);
    const bool fast = emuenv.display.active_vblank_rate.load(std::memory_order_relaxed) > 60;
    const uint32_t effective = (fast && game_min > 1u) ? 1u : game_min;
    if (sao.min_vblanks && is_valid_addr_range_size(emuenv.mem, sao.min_vblanks, sizeof(uint32_t)))
        *Ptr<uint32_t>(sao.min_vblanks).get(emuenv.mem) = effective;
    if (fast != sao.fast.exchange(fast, std::memory_order_relaxed))
        LOG_INFO("Sword Art Online: Hollow Fragment: {} fps", fast ? 60 : 30);
    const Address from = emuenv.kernel.get_thread(thread_id)->cpu->get_lr() & ~1u;
    if (from == sao.movie_save_ret)
        return game_min;
    return effective;
}

EXPORT(void, saoSetMinVblanks, uint32_t vblanks) {
    sao.game_min_vblanks.store(vblanks, std::memory_order_relaxed);
    const bool fast = emuenv.display.active_vblank_rate.load(std::memory_order_relaxed) > 60;
    const uint32_t effective = (fast && vblanks > 1u) ? 1u : vblanks;
    if (sao.min_vblanks && is_valid_addr_range_size(emuenv.mem, sao.min_vblanks, sizeof(uint32_t)))
        *Ptr<uint32_t>(sao.min_vblanks).get(emuenv.mem) = effective;
}

EXPORT(Address, saoSoundVblank) {
    const uint64_t vc = emuenv.display.vcount_60hz.load(std::memory_order_relaxed);
    if (vc == sao.last_snd_vcount.exchange(vc, std::memory_order_relaxed))
        return 0;
    return (sao.sound_mgr && is_valid_addr_range_size(emuenv.mem, sao.sound_mgr, sizeof(Address)))
        ? *Ptr<const Address>(sao.sound_mgr).get(emuenv.mem)
        : 0;
}

EXPORT(void, jstarsSetFrameRate, uint32_t fps) {
    if (fps != 0)
        jstars.game_fps = fps;
    jstars_sync_rate(emuenv, true);
}

EXPORT(float, jstarsGetFrameRateFloat) {
    if (!jstars.fast.load(std::memory_order_relaxed)) {
        return (jstars.fps_float && is_valid_addr_range_size(emuenv.mem, jstars.fps_float, sizeof(float)))
            ? *Ptr<const float>(jstars.fps_float).get(emuenv.mem)
            : 30.f;
    }
    const Address from = emuenv.kernel.get_thread(thread_id)->cpu->get_lr() & ~1u;
    if (std::binary_search(jstars.fixed30_flt_rets.begin(), jstars.fixed30_flt_rets.end(), from))
        return 30.f;
    return 60.f;
}

EXPORT(uint32_t, jstarsGetFrameRateInt) {
    if (!jstars.fast.load(std::memory_order_relaxed)) {
        return (jstars.fps_int && is_valid_addr_range_size(emuenv.mem, jstars.fps_int, sizeof(uint32_t)))
            ? *Ptr<const uint32_t>(jstars.fps_int).get(emuenv.mem)
            : 30u;
    }
    const Address from = emuenv.kernel.get_thread(thread_id)->cpu->get_lr() & ~1u;
    if (from == jstars.fixed30_int_ret)
        return 30u;
    if (std::binary_search(jstars.fixed15_int_rets.begin(), jstars.fixed15_int_rets.end(), from))
        return 15u;
    return 60u;
}

EXPORT(uint32_t, jstarsSyncFrame, uint32_t t_lo, uint32_t t_hi, uint32_t game_vblanks) {
    MemState &mem = emuenv.mem;
    if (jstars.time_state && is_valid_addr_range_size(mem, jstars.time_state, 32)) {
        uint32_t *const ts = Ptr<uint32_t>(jstars.time_state).get(mem);
        ts[0] = ts[4];
        ts[1] = ts[5];
        ts[2] = t_lo;
        ts[3] = t_hi;
        ts[6] = t_lo;
        ts[7] = t_hi;
    }
    if (jstars.vblank_cnt && is_valid_addr_range_size(mem, jstars.vblank_cnt, sizeof(uint32_t)))
        *Ptr<uint32_t>(jstars.vblank_cnt).get(mem) = 0;
    jstars.frame_idx.fetch_add(1u, std::memory_order_relaxed);
    jstars_sync_rate(emuenv, false);
    return jstars.fast.load(std::memory_order_relaxed) ? 1u : game_vblanks;
}

EXPORT(uint32_t, jstarsUiStepFlags, Address player) {
    MemState &mem = emuenv.mem;
    if (!player || !is_valid_addr_range_size(mem, player + jstars.ui_root, 8))
        return 0u;
    const Address root = *Ptr<const Address>(player + jstars.ui_root).get(mem);
    const Address clip_list = *Ptr<const Address>(player + jstars.ui_root + 4).get(mem);
    if (!root || !is_valid_addr_range_size(mem, root + 236, 12))
        return 0u;

    Address clips_arr = 0;
    uint32_t clip_count = 0;
    if (clip_list && is_valid_addr_range_size(mem, clip_list + 8, 8)) {
        clips_arr = *Ptr<const Address>(clip_list + 8).get(mem);
        clip_count = *Ptr<const uint32_t>(clip_list + 12).get(mem);
        if (!clips_arr || clip_count == 0 || clip_count > 4096
            || !is_valid_addr_range_size(mem, clips_arr, clip_count * sizeof(Address))) {
            clips_arr = 0;
            clip_count = 0;
        }
    }

    const auto has_cpp_goto = [&](Address clip) -> bool {
        if (!clip || !is_valid_addr_range_size(mem, clip + 236, 12))
            return false;
        const uint32_t flags = *Ptr<const uint32_t>(clip + 236).get(mem);
        const uint32_t action = *Ptr<const uint32_t>(clip + 244).get(mem);
        return (flags & 4u) != 0u && (action & 16u) == 0u;
    };

    bool step = true;
    if (jstars.fast.load(std::memory_order_relaxed)) {
        const uint32_t cur_frame = jstars.frame_idx.load(std::memory_order_relaxed);
        if (cur_frame != jstars.ui_stepped_frame) {
            jstars.ui_stepped_frame = cur_frame;
            jstars.ui_stepped_players.clear();
        }
        const bool already_stepped = std::find(jstars.ui_stepped_players.begin(), jstars.ui_stepped_players.end(), player)
            != jstars.ui_stepped_players.end();
        if (!already_stepped && (cur_frame & 1u) != 0u) {
            step = has_cpp_goto(root);
            if (!step && clips_arr) {
                const Address *const clips = Ptr<const Address>(clips_arr).get(mem);
                for (uint32_t i = 0; i < clip_count; ++i) {
                    if (has_cpp_goto(clips[i])) {
                        step = true;
                        break;
                    }
                }
            }
        }
        if (step && !already_stepped)
            jstars.ui_stepped_players.push_back(player);
    }

    const uint32_t keep_mask = step ? 0u : 16u;
    *Ptr<uint32_t>(root + 244).get(mem) &= keep_mask;
    if (clips_arr) {
        const Address *const clips = Ptr<const Address>(clips_arr).get(mem);
        for (uint32_t i = 0; i < clip_count; ++i) {
            const Address c = clips[i];
            if (c && is_valid_addr_range_size(mem, c + 244, sizeof(uint32_t)))
                *Ptr<uint32_t>(c + 244).get(mem) &= keep_mask;
        }
    }
    return step ? root : 0u;
}

EXPORT(SceInt32, noireWaitVblank60Hz) {
    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return 0;
    const uint64_t last = noire.last_vcount_60hz.load(std::memory_order_relaxed);
    SceInt32 res = 0;
    uint64_t vc = last;
    do {
        res = wait_vblank_start(emuenv, *thread, 1, false);
        if (res < 0)
            return res;
        vc = emuenv.display.vcount_60hz.load(std::memory_order_relaxed);
    } while (vc == last && emuenv.display.active_vblank_rate.load(std::memory_order_relaxed) > 60);
    noire.last_vcount_60hz.store(vc, std::memory_order_relaxed);
    noire_sync_rate(emuenv);
    return res;
}

EXPORT(uint32_t, noireGetVblanks) {
    MemState &mem = emuenv.mem;
    uint32_t vblanks = 2u;
    if (noire.mgr_ptr && is_valid_addr_range_size(mem, noire.mgr_ptr, sizeof(Address))) {
        const Address mgr = *Ptr<const Address>(noire.mgr_ptr).get(mem);
        if (mgr && is_valid_addr_range_size(mem, mgr + 0x58, sizeof(uint32_t)))
            vblanks = *Ptr<const uint32_t>(mgr + 0x58).get(mem);
    }
    if (noire.fast.load(std::memory_order_relaxed)) {
        const Address from = emuenv.kernel.get_thread(thread_id)->cpu->get_lr() & ~1u;
        if (std::binary_search(noire.duration_vblank_rets.begin(), noire.duration_vblank_rets.end(), from))
            return 2u;
        return 1u;
    }
    return vblanks;
}

EXPORT(uint32_t, noireGetFps) {
    MemState &mem = emuenv.mem;
    uint32_t fps = 30u;
    if (noire.mgr_ptr && is_valid_addr_range_size(mem, noire.mgr_ptr, sizeof(Address))) {
        const Address mgr = *Ptr<const Address>(noire.mgr_ptr).get(mem);
        if (mgr && is_valid_addr_range_size(mem, mgr + 0x60, sizeof(uint32_t)))
            fps = *Ptr<const uint32_t>(mgr + 0x60).get(mem);
    }
    if (noire.fast.load(std::memory_order_relaxed)) {
        const Address from = emuenv.kernel.get_thread(thread_id)->cpu->get_lr() & ~1u;
        if (std::binary_search(noire.real_fps_rets.begin(), noire.real_fps_rets.end(), from))
            return 60u;
        return 30u;
    }
    return fps;
}

EXPORT(float, noireGetFrameScale) {
    MemState &mem = emuenv.mem;
    float scale = 1.f;
    if (noire.mgr_ptr && is_valid_addr_range_size(mem, noire.mgr_ptr, sizeof(Address))) {
        const Address mgr = *Ptr<const Address>(noire.mgr_ptr).get(mem);
        if (mgr && is_valid_addr_range_size(mem, mgr + 0x64, sizeof(float)))
            scale = *Ptr<const float>(mgr + 0x64).get(mem);
    }
    return noire.fast.load(std::memory_order_relaxed) ? scale * 0.5f : scale;
}

EXPORT(void, noireMoveAddStart, Address obj, uint32_t frames, uint32_t delay, float start, float end) {
    MemState &mem = emuenv.mem;
    if (!obj || !is_valid_addr_range_size(mem, obj, 20))
        return;
    uint32_t f = frames & 0xFFFFu;
    uint32_t d = delay & 0xFFFFu;
    if (noire.fast.load(std::memory_order_relaxed)) {
        f = std::min<uint32_t>(f * 2u, 0xFFFFu);
        d = std::min<uint32_t>(d * 2u, 0xFFFFu);
    }
    *Ptr<uint16_t>(obj + 4).get(mem) = static_cast<uint16_t>(f);
    if (f == 0) {
        *Ptr<float>(obj + 8).get(mem) = end;
        return;
    }
    *Ptr<uint16_t>(obj + 6).get(mem) = static_cast<uint16_t>(d);
    *Ptr<float>(obj + 8).get(mem) = start;
    *Ptr<float>(obj + 12).get(mem) = end;
    *Ptr<float>(obj + 16).get(mem) = (end - start) / static_cast<float>(f);
}

EXPORT(void, noireMoveAccStart, Address obj, uint32_t frames, uint32_t delay, float start, float end) {
    MemState &mem = emuenv.mem;
    if (!obj || !is_valid_addr_range_size(mem, obj, 32))
        return;
    uint32_t f = frames & 0xFFFFu;
    uint32_t d = delay & 0xFFFFu;
    if (noire.fast.load(std::memory_order_relaxed)) {
        f = std::min<uint32_t>(f * 2u, 0xFFFFu);
        d = std::min<uint32_t>(d * 2u, 0xFFFFu);
    }
    *Ptr<uint16_t>(obj + 20).get(mem) = static_cast<uint16_t>(f);
    *Ptr<uint16_t>(obj + 4).get(mem) = static_cast<uint16_t>(f);
    if (f == 0) {
        *Ptr<float>(obj + 8).get(mem) = end;
        return;
    }
    const float fn = static_cast<float>(f);
    const float v0 = (end - start) * 2.f / fn;
    *Ptr<uint16_t>(obj + 6).get(mem) = static_cast<uint16_t>(d);
    *Ptr<float>(obj + 8).get(mem) = start;
    *Ptr<float>(obj + 12).get(mem) = end;
    *Ptr<float>(obj + 24).get(mem) = start;
    *Ptr<float>(obj + 28).get(mem) = v0;
    *Ptr<float>(obj + 16).get(mem) = -v0 / fn;
}

EXPORT(int32_t, noireScriptVmSteps, Address vm) {
    MemState &mem = emuenv.mem;
    if (!vm || !is_valid_addr_range_size(mem, vm + 0x26c, sizeof(uint32_t)))
        return 0;
    float &accum = *Ptr<float>(vm + 0x1dc).get(mem);
    const float speed = *Ptr<const float>(vm + 0x1e0).get(mem);
    const bool fast = noire.fast.load(std::memory_order_relaxed);
    float add = fast ? speed * 0.5f : speed;
    if (fast && speed >= 1.f) {
        const Address from = emuenv.kernel.get_thread(thread_id)->cpu->get_lr() & ~1u;
        const uint32_t step_count = (from == noire.action_vm_ret)
            ? static_cast<uint32_t>(*Ptr<const uint16_t>(vm + 0x26c).get(mem))
            : *Ptr<const uint32_t>(vm + 0x26c).get(mem);
        if (step_count == 0 && accum + add < 1.f)
            add = 1.f;
    }
    const float total = accum + add;
    const int32_t steps = static_cast<int32_t>(total);
    accum = total - static_cast<float>(steps);
    return steps;
}

EXPORT(Address, awSaoSyncRate) {
    MemState &mem = emuenv.mem;
    const int rate = emuenv.display.active_vblank_rate.load(std::memory_order_relaxed);
    const bool fast = rate > 60;
    // The game shows a frame every 2 vblanks: its shortest frame is 2/rate (1/60 s at 120 Hz), 1/30 s at 60 Hz
    *Ptr<float>(aw_sao.min_frame).get(mem) = fast ? 2.f / static_cast<float>(rate) : 1.f / 30.f;
    if (fast != aw_sao.fast.exchange(fast, std::memory_order_relaxed))
        LOG_INFO("Accel World vs. Sword Art Online: {} fps", fast ? rate / 2 : 30);
    return *Ptr<const Address>(aw_sao.input).get(mem);
}

// In place of the display callback's waits: a vblank, then until the interval (and after a late frame the extra
// vblanks) has gone by since the last frame, all counted in 60 Hz vcounts as on the console
EXPORT(void, onePieceUwrDisplayWait) {
    MemState &mem = emuenv.mem;
    const ThreadStateRef thread = emuenv.kernel.get_thread(thread_id);
    if (!thread)
        return;
    // what sceDisplayGetVcount returns
    const auto vcount = [&emuenv] { return static_cast<int32_t>(emuenv.display.vcount_60hz.load(std::memory_order_relaxed) & 0xFFFF); };
    // sceDisplayWaitVblankStart, up to the next 60 Hz vblank whatever the vblank rate
    const auto wait_vblank = [&] {
        const uint64_t from = emuenv.display.vcount_60hz.load(std::memory_order_relaxed);
        do {
            if (wait_vblank_start(emuenv, *thread, 1, false) < 0)
                return false;
        } while (emuenv.display.vcount_60hz.load(std::memory_order_relaxed) == from && emuenv.display.active_vblank_rate.load(std::memory_order_relaxed) > 60);
        return true;
    };
    if (!wait_vblank())
        return;
    int32_t &last = *Ptr<int32_t>(one_piece_uwr.last_vcount).get(mem);
    int32_t &extra = *Ptr<int32_t>(one_piece_uwr.extra).get(mem);
    const int32_t interval = *Ptr<const int32_t>(one_piece_uwr.interval).get(mem);
    int32_t diff = vcount() - last;
    if (diff < 0)
        diff += 0x10000;
    const int32_t wait_for = interval + extra;
    // A late frame: its next render is skipped, and the frame after it waits for both (the game adds 2, its interval)
    if (*Ptr<const uint8_t>(one_piece_uwr.skip_on).get(mem) != 0 && interval < diff) {
        *Ptr<int32_t>(one_piece_uwr.skip_count).get(mem) = 1;
        extra = interval;
    } else
        extra = 0;
    while (diff < wait_for && wait_vblank())
        ++diff;
    last = vcount();
}

// At the top of each frame of the main loop: the tick count and the interval follow the vblank rate
EXPORT(uint32_t, onePieceUwrSyncRate) {
    MemState &mem = emuenv.mem;
    auto &uwr = one_piece_uwr;
    uint32_t &ticks = *Ptr<uint32_t>(uwr.ticks).get(mem);
    uint32_t &interval = *Ptr<uint32_t>(uwr.interval).get(mem);
    // The game sets both once at boot, before its first frame
    if (!uwr.game_ticks) {
        uwr.game_ticks = ticks;
        uwr.game_interval = interval;
    }
    const bool fast = emuenv.display.active_vblank_rate.load(std::memory_order_relaxed) > 60;
    const uint32_t want_ticks = fast ? 1u : uwr.game_ticks;
    if (ticks != want_ticks) {
        const float scale = static_cast<float>(want_ticks) / static_cast<float>(ticks);
        for (const Address value : uwr.cached)
            *Ptr<float>(value).get(mem) *= scale;
        ticks = want_ticks;
        *Ptr<float>(uwr.tick_dt).get(mem) = static_cast<float>(want_ticks) / 60.f;
    }
    interval = fast ? 1u : uwr.game_interval;
    if (fast != uwr.fast) {
        uwr.fast = fast;
        LOG_INFO("One Piece: Unlimited World Red: {} fps", fast ? 60 : 30);
    }
    return *Ptr<const uint32_t>(uwr.frame_flag).get(mem);
}

EXPORT(Address, soulSacrificeFrameTimer) {
    MemState &mem = emuenv.mem;
    const Address holder = *Ptr<const Address>(soul_sacrifice.holder).get(mem);
    const Address timer = holder ? *Ptr<const Address>(holder).get(mem) : 0;
    if (!timer)
        return 0;
    // { u64 period, u64 now, u64 last, u32 fps, u32, u64 units, float dt }, in microseconds
    uint32_t *const words = Ptr<uint32_t>(timer).get(mem);
    if (timer != soul_sacrifice.timer) {
        soul_sacrifice.timer = timer;
        soul_sacrifice.game_period = words[0];
    }
    const bool fast = emuenv.display.active_vblank_rate.load(std::memory_order_relaxed) > 60;
    words[0] = fast ? words[8] / 60 : soul_sacrifice.game_period;
    if (fast != soul_sacrifice.fast.exchange(fast, std::memory_order_relaxed))
        LOG_INFO("Soul Sacrifice Delta: {} fps", fast ? 60 : 30);
    return timer;
}

#ifdef VITA3K_IDENTITY_MEMORY
// Where a Thumb-2 blx (immediate) goes, or 0 if not a blx
Address blx_target(Address pc, uint16_t hw0, uint16_t hw1) {
    if ((hw0 & 0xF800) != 0xF000 || (hw1 & 0xD001) != 0xC000)
        return 0;
    const uint32_t sign = (hw0 >> 10) & 1;
    const uint32_t i1 = ~(hw1 >> 13 ^ sign) & 1;
    const uint32_t i2 = ~(hw1 >> 11 ^ sign) & 1;
    const uint32_t offset = (sign ? 0xFF000000u : 0u) | i1 << 23 | i2 << 22 | (hw0 & 0x3FFu) << 12 | (hw1 & 0x7FEu) << 1;
    return ((pc + 4) & ~3u) + offset;
}

// Some Vita 2D renderers (e.g. Vridge / D3P titles: Storm Lover V, Storm Lover 2nd V,
// Bad Apple Wars, Otoko Yuukaku, Vamwolf Cross) allocate their vertex ring buffers as
// USER_RW_UNCACHE and guard every sceGxmSetVertexStream / sceGxmDraw with
// ((ptr & 0xF0000000) == 0x70000000). With VITA3K_IDENTITY_MEMORY, guest memory lives
// in 0x80000000-0xBFFFFFFF, so uncached buffers fall outside 0x70000000 and all 2D draws
// are silently skipped. Only patch guards whose skipped block actually calls both
// sceGxmSetVertexStream and sceGxmDraw, rewriting them to ((ptr & 0xC0000000) == 0x80000000)
// so the identity window passes while null pointers are still rejected.
void fix_uncached_draw_checks(EmuEnvState &emuenv, const SceKernelModuleInfo &module) {
    constexpr uint32_t NID_SCE_GXM_DRAW = 0xBC059AFC;
    constexpr uint32_t NID_SCE_GXM_SET_VERTEX_STREAM = 0x895DF2E9;

    SceKernelModulePtr kernel_module;
    {
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        if (const auto it = emuenv.kernel.loaded_modules.find(module.modid); it != emuenv.kernel.loaded_modules.end())
            kernel_module = it->second;
    }
    if (!kernel_module)
        return;

    MemState &mem = emuenv.mem;
    const std::vector<Address> draw_stubs = find_module_imports(mem, *kernel_module, NID_SCE_GXM_DRAW);
    const std::vector<Address> vtx_stubs = find_module_imports(mem, *kernel_module, NID_SCE_GXM_SET_VERTEX_STREAM);
    if (draw_stubs.empty() || vtx_stubs.empty())
        return;

    size_t patched = 0;
    for (const SceKernelSegmentInfo &segment : module.segments) {
        if ((segment.perms & 1) == 0 || !segment.vaddr || segment.memsz < 10)
            continue;
        const uint8_t *const code = segment.vaddr.cast<const uint8_t>().get(mem);
        for (uint32_t off = 0; off + 10 <= segment.memsz; off += 2) {
            uint16_t hw0, hw1;
            std::memcpy(&hw0, code + off, sizeof(hw0));
            std::memcpy(&hw1, code + off + 2, sizeof(hw1));
            // ands.w rD, rN, #0xF0000000 (Thumb-2: F01N 4D70)
            if ((hw0 & 0xFFF0) != 0xF010 || (hw1 & 0xF0FF) != 0x4070)
                continue;
            const uint16_t rd = (hw1 >> 8) & 0xF;
            for (uint32_t gap : { 0u, 2u, 4u }) {
                const uint32_t cmp_off = off + 4 + gap;
                if (cmp_off + 6 > segment.memsz)
                    continue;
                if (gap == 2 || gap == 4) {
                    uint16_t mid;
                    std::memcpy(&mid, code + off + 4, sizeof(mid));
                    const bool is_32bit = (mid & 0xF800) == 0xE800 || (mid & 0xF000) == 0xF000;
                    if ((gap == 4) != is_32bit)
                        continue;
                }
                uint16_t c0, c1, bne;
                std::memcpy(&c0, code + cmp_off, sizeof(c0));
                std::memcpy(&c1, code + cmp_off + 2, sizeof(c1));
                std::memcpy(&bne, code + cmp_off + 4, sizeof(bne));
                // cmp.w rD, #0x70000000 (F1BD 4FE0); bne.n forward (D101..D17F)
                const uint32_t disp = bne & 0xFFu;
                if (c0 != static_cast<uint16_t>(0xF1B0 | rd) || c1 != 0x4FE0 || (bne & 0xFF00) != 0xD100 || disp == 0 || disp >= 0x80)
                    continue;
                const uint32_t target_off = cmp_off + 8 + disp * 2;
                const uint32_t scan_end = std::min<uint32_t>(target_off, segment.memsz);
                bool calls_vtx = false;
                bool calls_draw = false;
                for (uint32_t q = cmp_off + 6; q + 4 <= scan_end; q += 2) {
                    uint16_t b0, b1;
                    std::memcpy(&b0, code + q, sizeof(b0));
                    std::memcpy(&b1, code + q + 2, sizeof(b1));
                    const Address target = blx_target(segment.vaddr.address() + q, b0, b1);
                    if (!target)
                        continue;
                    if (std::ranges::contains(vtx_stubs, target))
                        calls_vtx = true;
                    if (std::ranges::contains(draw_stubs, target))
                        calls_draw = true;
                }
                if (!calls_vtx || !calls_draw)
                    continue;
                // Rewrite to: ands.w rD, rN, #0xC0000000 (4D40) and cmp.w rD, #0x80000000 (4F00)
                const uint16_t new_and_hi = static_cast<uint16_t>((hw1 & 0xFF00) | 0x40);
                const uint16_t new_cmp_hi = 0x4F00;
                const Address and_at = segment.vaddr.address() + off + 2;
                const Address cmp_at = segment.vaddr.address() + cmp_off + 2;
                if (write_guest_code(mem, and_at, &new_and_hi, sizeof(new_and_hi))
                    && write_guest_code(mem, cmp_at, &new_cmp_hi, sizeof(new_cmp_hi)))
                    patched++;
                else
                    LOG_ERROR("{}: writing uncached-region check fix at 0x{:08X} failed", module.module_name, segment.vaddr.address() + off);
                break;
            }
        }
    }
    if (patched)
        LOG_INFO("{}: patched {} uncached-region draw checks for identity memory", module.module_name, patched);
}

// On ARMv7 (PS Vita), Thumb-2 LDR.W PC, [Rn, Rm, LSL #2] tolerates a 2-byte-aligned
// jump-table base (e.g. GameMonkey Script's bytecode VM in PixelJunk Shooter Ultimate,
// where ADDW R8, PC, #50 sets R8 to a % 4 == 2 address). On ARMv8 AArch32 (Switch 1),
// LDR PC from an unaligned address strictly raises an Alignment Fault. While
// native_cpu.cpp emulates those faults as a fallback, hot interpreter loops trap on
// every opcode and waste >50% of a CPU core. At module load time, detect unaligned
// Thumb-2 ADDW Rd, PC, #imm12 jump-table bases feeding LDR.W PC, [Rd, Rm, LSL #2],
// copy each table to 4-byte-aligned guest memory, store that pointer in the 4-byte-
// aligned slot at (table + 2) inside the now-unused old table, and rewrite ADDW to
// LDR.W Rd, [PC, #(imm12 + 2)] so every dispatch runs natively with zero traps.
void fix_unaligned_jump_tables(EmuEnvState &emuenv, const SceKernelModuleInfo &module) {
    struct Candidate {
        Address seg_start = 0;
        uint32_t addw_off = 0;
        uint32_t table_off = 0;
        uint16_t rd = 0;
        uint16_t literal_off = 0;
        uint32_t ldr_pc_count = 0;
        std::vector<uint32_t> targets;
    };

    MemState &mem = emuenv.mem;
    std::vector<Candidate> candidates;

    for (const SceKernelSegmentInfo &segment : module.segments) {
        if ((segment.perms & 1) == 0 || !segment.vaddr || segment.memsz < 24)
            continue;
        const Address seg_start = segment.vaddr.address();
        const uint32_t seg_size = segment.memsz;
        const Address seg_end = seg_start + seg_size;
        const uint8_t *const code = segment.vaddr.cast<const uint8_t>().get(mem);

        for (uint32_t off = 0; off + 4 <= seg_size; off += 2) {
            uint16_t hw0, hw1;
            std::memcpy(&hw0, code + off, sizeof(hw0));
            std::memcpy(&hw1, code + off + 2, sizeof(hw1));
            // Thumb-2 ADDW Rd, PC, #imm12: 1111 0 i 10 0000 1111 | 0 imm3 Rd imm8
            if ((hw0 & 0xFBFFu) != 0xF20Fu || (hw1 & 0x8000u) != 0u)
                continue;
            const uint16_t rd = (hw1 >> 8) & 0xFu;
            if (rd > 12u)
                continue;
            const uint32_t imm12 = (static_cast<uint32_t>((hw0 >> 10) & 1u) << 11)
                | (static_cast<uint32_t>((hw1 >> 12) & 7u) << 8)
                | static_cast<uint32_t>(hw1 & 0xFFu);
            const Address pc = seg_start + off;
            const Address aligned_pc = (pc + 4u) & ~3u;
            const Address table_addr = aligned_pc + imm12;
            if ((table_addr & 3u) != 2u || imm12 + 2u > 4095u)
                continue;
            if (table_addr < seg_start || table_addr + 16u > seg_end)
                continue;
            const uint32_t table_off = table_addr - seg_start;

            // Collect contiguous odd Thumb target pointers starting at table_addr.
            uint32_t max_end = seg_size;
            std::vector<uint32_t> targets;
            Address max_target_addr = table_addr;
            for (uint32_t pos = table_off; pos + 4 <= max_end && targets.size() < 2048; pos += 4) {
                uint32_t target;
                std::memcpy(&target, code + pos, sizeof(target));
                if ((target & 1u) == 0u)
                    break;
                const Address target_addr = target & ~1u;
                if (target_addr < seg_start || target_addr >= seg_end)
                    break;
                const uint32_t dist = target_addr >= table_addr ? target_addr - table_addr : table_addr - target_addr;
                if (dist > 0x10000u)
                    break;
                if (target_addr > table_addr)
                    max_end = std::min<uint32_t>(max_end, target_addr - seg_start);
                if (target_addr > max_target_addr)
                    max_target_addr = target_addr;
                targets.push_back(target);
            }
            if (targets.size() < 4)
                continue;

            // Require at least one Thumb-2 LDR.W PC, [Rd, Rm, LSL #2] within the target span.
            const uint32_t scan_end = std::min<uint32_t>(seg_size, (max_target_addr - seg_start) + 0x100u);
            uint32_t ldr_pc_count = 0;
            for (uint32_t q = off + 4; q + 4 <= scan_end; q += 2) {
                uint16_t a, b;
                std::memcpy(&a, code + q, sizeof(a));
                std::memcpy(&b, code + q + 2, sizeof(b));
                if (a == static_cast<uint16_t>(0xF850u | rd) && (b & 0xFFF0u) == 0xF020u)
                    ldr_pc_count++;
            }
            if (ldr_pc_count == 0)
                continue;

            // Ensure no other PC-relative address or literal in this segment points into
            // the old unaligned table before we reuse (table_addr + 2) for the pointer literal.
            const Address table_end = table_addr + static_cast<uint32_t>(targets.size() * 4);
            bool aliased = false;
            for (uint32_t q = 0; q + 4 <= seg_size; q += 2) {
                if (q == off)
                    continue;
                uint16_t a, b;
                std::memcpy(&a, code + q, sizeof(a));
                std::memcpy(&b, code + q + 2, sizeof(b));
                const Address q_pc = seg_start + q;
                const Address q_aligned = (q_pc + 4u) & ~3u;
                // 32-bit ADDW/SUBW Rd, PC, #imm12
                if (((a & 0xFBFFu) == 0xF20Fu || (a & 0xFBFFu) == 0xF2AFu) && (b & 0x8000u) == 0u) {
                    const uint32_t q_imm = (static_cast<uint32_t>((a >> 10) & 1u) << 11)
                        | (static_cast<uint32_t>((b >> 12) & 7u) << 8)
                        | static_cast<uint32_t>(b & 0xFFu);
                    const Address dst = (a & 0x00A0u) == 0x00A0u ? q_aligned - q_imm : q_aligned + q_imm;
                    if (dst >= table_addr && dst < table_end) {
                        aliased = true;
                        break;
                    }
                }
                // 16-bit ADR Rd, #imm8*4
                if ((a & 0xF800u) == 0xA000u) {
                    const Address dst = q_aligned + static_cast<uint32_t>(a & 0xFFu) * 4u;
                    if (dst >= table_addr && dst < table_end) {
                        aliased = true;
                        break;
                    }
                }
                // Aligned 32-bit literal pool word
                if ((q & 3u) == 0u) {
                    uint32_t word;
                    std::memcpy(&word, code + q, sizeof(word));
                    if (word >= table_addr && word < table_end) {
                        aliased = true;
                        break;
                    }
                }
            }
            if (aliased)
                continue;

            // Skip overlapping candidates.
            const bool overlaps = std::ranges::any_of(candidates, [&](const Candidate &c) {
                if (c.seg_start != seg_start)
                    return false;
                const uint32_t c_end = c.table_off + static_cast<uint32_t>(c.targets.size() * 4);
                const uint32_t my_end = table_off + static_cast<uint32_t>(targets.size() * 4);
                return table_off < c_end && my_end > c.table_off;
            });
            if (overlaps)
                continue;

            candidates.push_back(Candidate{
                seg_start,
                off,
                table_off,
                rd,
                static_cast<uint16_t>(imm12 + 2u),
                ldr_pc_count,
                std::move(targets),
            });
        }
    }

    if (candidates.empty())
        return;

    uint32_t total_bytes = 0;
    for (const Candidate &c : candidates)
        total_bytes += static_cast<uint32_t>(c.targets.size() * sizeof(uint32_t));

    const Address pool = alloc(mem, total_bytes, "aligned_jump_tables");
    if (!pool || (pool & 3u) != 0u) {
        LOG_WARN("{}: could not allocate {} bytes for aligned jump tables", module.module_name, total_bytes);
        return;
    }

    uint32_t cursor = 0;
    for (const Candidate &c : candidates) {
        const uint32_t table_bytes = static_cast<uint32_t>(c.targets.size() * sizeof(uint32_t));
        const Address aligned_table = pool + cursor;
        cursor += table_bytes;

        std::memcpy(Ptr<uint8_t>(aligned_table).get(mem), c.targets.data(), table_bytes);

        const Address addw_at = c.seg_start + c.addw_off;
        const Address table_at = c.seg_start + c.table_off;
        const Address literal_at = table_at + 2u;
        // Thumb-2 LDR.W Rd, [PC, #+imm12]: F8DF | (Rd << 12) | imm12
        const uint16_t ldr_w[2] = {
            0xF8DFu,
            static_cast<uint16_t>((c.rd << 12) | (c.literal_off & 0xFFFu)),
        };
        if (write_guest_code(mem, literal_at, &aligned_table, sizeof(aligned_table))
            && write_guest_code(mem, addw_at, ldr_w, sizeof(ldr_w))) {
            LOG_INFO("{}: aligned unaligned jump table 0x{:08X} ({} entries, {} dispatches) -> 0x{:08X} at 0x{:08X}",
                module.module_name, table_at, c.targets.size(), c.ldr_pc_count, aligned_table, addw_at);
        } else {
            LOG_ERROR("{}: failed to redirect unaligned jump table at 0x{:08X}", module.module_name, addw_at);
        }
    }
}
#endif

void apply_guest_code_fixes(EmuEnvState &emuenv, const SceKernelModuleInfo &module) {
#ifndef VITA3K_IDENTITY_MEMORY
    code_kernel = &emuenv.kernel;
#endif
    if (is_module(module, NFS_MOST_WANTED))
        find_nfs_frame_rate(emuenv, module);
    if (is_module(module, EPIC_MICKEY_2))
        find_epic_mickey_frame_rate(emuenv, module);
    if (std::strcmp(module.module_name, DEAD_NATION) == 0)
        find_dead_nation_frame_rate(emuenv, module);
    if (std::strcmp(module.module_name, "eboot") == 0) {
        find_gravity_rush_frame_rate(emuenv, module);
        find_senran_kagura_frame_rate(emuenv, module);
    }
    if (is_module(module, SENRAN_KAGURA_SV))
        find_senran_kagura_sv_frame_rate(emuenv, module);
    if (std::strcmp(module.module_name, UPPERS) == 0)
        find_uppers_frame_rate(emuenv, module);
    if (std::strcmp(module.module_name, SAO_HOLLOW_FRAGMENT) == 0)
        find_sao_frame_rate(emuenv, module);
    if (std::strcmp(module.module_name, JSTARS_VICTORY_VS) == 0)
        find_jstars_frame_rate(emuenv, module);
    if (std::strcmp(module.module_name, HYPERDEVOTION_NOIRE) == 0)
        find_hyperdevotion_noire_frame_rate(emuenv, module);
    if (is_module(module, SOUL_SACRIFICE))
        find_soul_sacrifice_frame_rate(emuenv, module);
    if (is_module(module, AW_VS_SAO))
        find_aw_sao_frame_rate(emuenv, module);
    if (is_module(module, ONE_PIECE_UWR))
        find_one_piece_uwr_frame_rate(emuenv, module);
    if (is_module(module, ONE_PIECE_BB))
        find_one_piece_bb_frame_rate(emuenv, module);
#ifdef VITA3K_IDENTITY_MEMORY
    fix_uncached_draw_checks(emuenv, module);
    fix_unaligned_jump_tables(emuenv, module);
#endif
    if (std::strcmp(module.module_name, "BootVita") == 0 || std::strcmp(module.module_name, "NetBootVita") == 0)
        find_ratchet_ticks(emuenv, module);
    // Jak 2 and 3 measure their frames against the vblank
    if (is_module(module, "Jak2_") || is_module(module, "Jak3_") || (is_module(module, "Jak1_") && find_jak_ticks(emuenv, module))) {
        emuenv.display.keep_60hz = true;
        LOG_INFO("{}: 60 fps with the vblank above 60 Hz", module.module_name);
    }

    for (const GuestCodeFix &fix : fixes) {
        if (!is_module(module, fix.module))
            continue;
        const std::vector<int> pattern = parse_bytes(fix.pattern);
        const std::vector<int> replacement = parse_bytes(fix.replacement);

        const std::vector<Address> sites = find_code(emuenv.mem, module, pattern);
        if (sites.empty())
            continue;
        if (sites.size() > 1) {
            LOG_WARN("{}: {}: code found {} times, not applied", module.module_name, fix.description, sites.size());
            continue;
        }

        // each run of replaced bytes is written front to back and read back
        const Address site = sites.front();
        bool applied = true;
        for (size_t start = 0; start < replacement.size() && applied;) {
            if (replacement[start] < 0) {
                start++;
                continue;
            }
            size_t end = start;
            std::vector<uint8_t> run;
            while (end < replacement.size() && replacement[end] >= 0)
                run.push_back(static_cast<uint8_t>(replacement[end++]));
            const Address at = site + static_cast<Address>(start);
            applied = write_guest_code(emuenv.mem, at, run.data(), static_cast<uint32_t>(run.size()))
                && std::memcmp(Ptr<const uint8_t>(at).get(emuenv.mem), run.data(), run.size()) == 0;
            start = end;
        }
        if (applied)
            LOG_INFO("{}: {} (guest code fix at 0x{:08X})", module.module_name, fix.description, site);
        else
            LOG_ERROR("{}: {}: writing the guest code at 0x{:08X} failed", module.module_name, fix.description, site);
    }
}

void update_guest_frame_rate(EmuEnvState &emuenv) {
#ifndef VITA3K_IDENTITY_MEMORY
    code_kernel = &emuenv.kernel;
#endif
    MemState &mem = emuenv.mem;
    bool has_nfs = false;
    bool has_epic_mickey = false;
    {
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        has_nfs = nfs.modules != 0 && std::ranges::any_of(emuenv.kernel.loaded_modules, [](const auto &module) { return is_module(module.second->info, NFS_MOST_WANTED); });
        has_epic_mickey = epic_mickey.app != 0 && std::ranges::any_of(emuenv.kernel.loaded_modules, [](const auto &module) { return is_module(module.second->info, EPIC_MICKEY_2); });
    }

    if (has_epic_mickey && is_valid_addr_range_size(mem, epic_mickey.app + epic_mickey.min_period, sizeof(float))) {
        const bool fast = emuenv.display.vblank_rate > 60;
        *Ptr<float>(epic_mickey.app + epic_mickey.min_period).get(mem) = fast ? 1.f / 60.f : 1.f / 30.f;
        LOG_INFO("Disney Epic Mickey 2: {} fps", fast ? 60 : 30);
    }

    if (!has_nfs)
        return;

    const auto read_address = [&mem](Address address) {
        return is_valid_addr_range_size(mem, address, sizeof(Address)) ? *Ptr<const Address>(address).get(mem) : 0;
    };
    const Address system_state = read_address(nfs.modules + 12);
    const Address system = system_state ? read_address(system_state + 4) : 0;
    const Address game = system - 16; // the system module is its first part
    if (!system || !is_valid_addr_range_size(mem, game, nfs.most_steps + 1))
        return;
    float &step = *Ptr<float>(system + nfs.steps[0]).get(mem);
    float &catching_up = *Ptr<float>(system + nfs.steps[1]).get(mem);
    NfsFrameLimiter &limiter = *Ptr<NfsFrameLimiter>(game + nfs.limiter).get(mem);
    if (step != catching_up || std::abs(step * 1e6f - static_cast<float>(limiter.step)) > 2.f) {
        LOG_WARN("Need for Speed Most Wanted: frame rate not found, the vblank rate counts from the next start");
        return;
    }

    const bool fast = emuenv.display.vblank_rate > 60;
    step = catching_up = fast ? 1.f / 60.f : 1.f / 30.f;
    *Ptr<uint8_t>(game + nfs.most_steps).get(mem) = fast ? 3 : 2;
    // It counts from zero again, as when the game starts
    limiter.step = fast ? 16666 : 33333;
    limiter.tolerance = limiter.step / 10;
    limiter.last_time = limiter.elapsed = 0;
    limiter.last_steps = limiter.steps = limiter.extra_steps = 0;
    LOG_INFO("Need for Speed Most Wanted: {} fps", fast ? 60 : 30);
}
