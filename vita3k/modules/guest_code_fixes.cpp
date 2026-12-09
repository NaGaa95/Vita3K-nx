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

#include <modules/guest_code_fixes.h>
#include <modules/module_parent.h>

#include <cpu/state.h>
#include <display/state.h>
#include <emuenv/state.h>
#include <kernel/state.h>
#include <kernel/types.h>
#include <mem/functions.h>
#include <mem/ptr.h>
#include <module/module.h>
#include <util/log.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct GuestCodeFix {
    const char *module; // SceKernelModuleInfo::module_name
    const char *description;
    const char *pattern; // hex bytes to find; ?? matches any byte
    const char *replacement; // hex bytes written over the start of the match; ?? keeps the byte that is there
};

constexpr const char *NFS_MOST_WANTED = "Hawaii_VITA";

// clang-format off
constexpr GuestCodeFix fixes[] = {
    // libfios2 as shipped with Resistance: Burning Skies, Sonic & All-Stars Racing Transformed, Madden NFL 13 and
    // Need for Speed Most Wanted. "ExecuteChunk" drops the scheduler lock while it dispatches a chunk; on "would block"
    // it puts the chunk back and advances the scan cursor with cursor + 1. A kick in between (a zlib job finishing sets
    // the cursor to 0 and signals a scheduler that is not waiting yet) becomes 1, so the entry at queue position 0 is
    // never looked at again: a finished decompression job stays queued holding the archive buffers and every later read
    // waits behind it. Later libfios2 builds guard the increment with a kick counter. Here the cursor only advances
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
    // libsceavplayer as loaded from the firmware. sceAvPlayerJumpToTime reads the player state, posts the jump to the
    // controller thread and then sleeps in 100 us steps until the state differs, for as long as it takes. Killzone
    // Mercenary holds its own lock across JumpToTime while its jump callback takes that same lock: when the callback for
    // one jump arrives while the next JumpToTime waits, the controller blocks on the lock, never takes the new jump and
    // the wait never ends (on hardware the callback lands within a few ms). The wait now gives up after 1000 checks and
    // returns success, so the game releases its lock and the controller takes the queued jump. The state getter the loop
    // called (r0 + 0x50) is inlined to make room for the count.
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

// Writes over code of a module that has not run yet. Anything already translated from it is dropped.
bool write_code(EmuEnvState &emuenv, Address address, const void *code, size_t size) {
    uint8_t *const destination = Ptr<uint8_t>(address).get(emuenv.mem);
    if (!destination)
        return false;
    std::memcpy(destination, code, size);
    emuenv.kernel.invalidate_jit_cache(address, size);
    return std::memcmp(destination, code, size) == 0;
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
    uint32_t pad2;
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
    if (write_code(emuenv, most + 14, three_steps, sizeof(three_steps)) && write_code(emuenv, step + 6, &one_60th, sizeof(one_60th))
        && write_code(emuenv, step + 18, &one_60th, sizeof(one_60th)))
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

// Thumb code that jumps to ARM code or calls it, through ip
std::array<uint16_t, 5> branch_code(Address target, bool call) {
    const auto mov = [](uint32_t opcode, uint32_t value) {
        return std::array{ static_cast<uint16_t>(opcode | (value >> 11 & 1) << 10 | value >> 12), static_cast<uint16_t>((value >> 8 & 7) << 12 | 12 << 8 | (value & 0xFF)) };
    };
    const auto low = mov(0xF240, target & 0xFFFF);
    const auto high = mov(0xF2C0, target >> 16);
    return { low[0], low[1], high[0], high[1], static_cast<uint16_t>(call ? 0x47E0 : 0x4760) }; // movw ip; movt ip; blx ip or bx ip
}

// ARM code that calls one of our functions
Address make_stub(MemState &mem, uint32_t nid) {
    return *create_vtable({ nid }, mem).cast<const Address>().get(mem);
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
    const Address flag = mov_value(mem, hidden, hidden + 4);
    const Address stub = make_stub(mem, 0x795231B8);
    const auto jump = branch_code(stub, false);
    if (!stub || !write_code(emuenv, hidden, jump.data(), sizeof(jump)))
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
    const Address stub = sites.size() == 1 ? make_stub(mem, 0xD765AAC8) : 0;
    const auto call = branch_code(stub, true);
    const uint16_t code[] = { 0xF857, 0x0CF0, call[0], call[1], call[2], call[3], call[4], 0x1C02, 0xF3AF, 0x8000 }; // ldr.w r0,[r7,#-0xf0]; the call; adds r2,r0,#0; nop.w
    return stub && write_code(emuenv, sites.front(), code, sizeof(code));
}

} // namespace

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

void apply_guest_code_fixes(EmuEnvState &emuenv, const SceKernelModuleInfo &module) {
    if (is_module(module, NFS_MOST_WANTED))
        find_nfs_frame_rate(emuenv, module);
    if (std::strcmp(module.module_name, "BootVita") == 0 || std::strcmp(module.module_name, "NetBootVita") == 0)
        find_ratchet_ticks(emuenv, module);
    // Jak 2 and 3 measure their frames against the vblank
    if (is_module(module, "Jak2_") || is_module(module, "Jak3_") || (is_module(module, "Jak1_") && find_jak_ticks(emuenv, module))) {
        emuenv.display.keep_60hz = true;
        LOG_INFO("{}: 60 fps with the vblank above 60 Hz", module.module_name);
    }

    for (const GuestCodeFix &fix : fixes) {
        if (std::strcmp(module.module_name, fix.module) != 0)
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

        // each run of replaced bytes is written and read back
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
            applied = write_code(emuenv, site + static_cast<Address>(start), run.data(), run.size());
            start = end;
        }
        if (applied)
            LOG_INFO("{}: {} (guest code fix at 0x{:08X})", module.module_name, fix.description, site);
        else
            LOG_ERROR("{}: {}: writing the guest code at 0x{:08X} failed", module.module_name, fix.description, site);
    }
}

void update_guest_frame_rate(EmuEnvState &emuenv) {
    MemState &mem = emuenv.mem;
    {
        const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
        if (!nfs.modules || std::ranges::none_of(emuenv.kernel.loaded_modules, [](const auto &module) { return is_module(module.second->info, NFS_MOST_WANTED); }))
            return;
    }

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
    NfsFrameLimiter limiter;
    if (!copy_from_guest(mem, &limiter, game + nfs.limiter, sizeof(limiter)))
        return;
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
    copy_to_guest(mem, game + nfs.limiter, &limiter, sizeof(limiter));
    LOG_INFO("Need for Speed Most Wanted: {} fps", fast ? 60 : 30);
}
