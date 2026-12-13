// Vita3K emulator project
// Copyright (C) 2026 Vita3K team

#include <util/save_activity.h>

#include <atomic>
#include <chrono>
#include <cstdint>

namespace {
constexpr int64_t HOLD_MS = 2000;
std::atomic<int64_t> last_write_ms{ -HOLD_MS };

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
} // namespace

void save_activity_mark() {
    last_write_ms.store(now_ms(), std::memory_order_relaxed);
}

bool save_activity_recent() {
    return now_ms() - last_write_ms.load(std::memory_order_relaxed) < HOLD_MS;
}
