// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>

#if defined(__aarch64__) && (defined(__ARM_FEATURE_AES) || defined(__ARM_FEATURE_CRYPTO))
#define CHANGE_HASH_AES
#include <arm_neon.h>
#elif defined(VITA3K_SWITCH32)
#define CHANGE_HASH_AES
#include <arm_neon.h>
// only here, the rest is built for an FPU without AES
#pragma GCC push_options
#pragma GCC target("fpu=crypto-neon-fp-armv8")
#else
#include <xxhash.h>
#endif

// Hash used to tell if memory has changed. Its values differ between machines: never save them.
// With AES instructions each 16 bytes take one round, which is faster than XXH3 on the Switch.
// A round is a permutation, so a change within 16 bytes always changes the hash state.
inline uint64_t change_hash(const void *data, size_t size) {
#ifdef CHANGE_HASH_AES
    const auto round = [](const uint8x16_t state, const uint8x16_t block) {
        return vaesmcq_u8(vaeseq_u8(state, block));
    };
    const auto seed = [](const uint64_t value) {
        return vreinterpretq_u8_u64(vcombine_u64(vcreate_u64(value * 0x9E3779B97F4A7C15ull), vcreate_u64(~value * 0xC2B2AE3D27D4EB4Full)));
    };

    const auto *bytes = static_cast<const uint8_t *>(data);
    const size_t total_size = size;
    uint8x16_t hash = seed(1 + total_size);

    if (size >= 128) {
        // the result of a round takes a few cycles, eight independent ones hide it
        uint8x16_t s0 = seed(2), s1 = seed(3), s2 = seed(4), s3 = seed(5);
        uint8x16_t s4 = seed(6), s5 = seed(7), s6 = seed(8), s7 = seed(9);
        do {
            __builtin_prefetch(bytes + 512);
            __builtin_prefetch(bytes + 576);
            const uint8x16x4_t low = vld1q_u8_x4(bytes);
            const uint8x16x4_t high = vld1q_u8_x4(bytes + 64);
            s0 = round(s0, low.val[0]);
            s1 = round(s1, low.val[1]);
            s2 = round(s2, low.val[2]);
            s3 = round(s3, low.val[3]);
            s4 = round(s4, high.val[0]);
            s5 = round(s5, high.val[1]);
            s6 = round(s6, high.val[2]);
            s7 = round(s7, high.val[3]);
            bytes += 128;
            size -= 128;
        } while (size >= 128);
        // the order matters, so that swapped lanes do not give the same hash
        for (const uint8x16_t lane : { s0, s1, s2, s3, s4, s5, s6, s7 })
            hash = round(hash, lane);
    }

    for (; size >= 16; bytes += 16, size -= 16)
        hash = round(hash, vld1q_u8(bytes));
    if (size > 0) {
        uint8_t last[16] = {};
        memcpy(last, bytes, size);
        hash = round(hash, vld1q_u8(last));
    }

    hash = round(hash, seed(10));
    hash = round(hash, seed(11));
    hash = round(hash, seed(12));
    return vgetq_lane_u64(vreinterpretq_u64_u8(hash), 0);
#else
    return XXH3_64bits(data, size);
#endif
}

#ifdef VITA3K_SWITCH32
#pragma GCC pop_options
#endif
