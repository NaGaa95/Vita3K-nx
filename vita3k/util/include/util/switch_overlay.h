#pragma once

#include <cstdint>

// SaltyNX's FPS overlay (NX-FPS). The Switch 2 has no SaltyNX: overlays read
// the same from this program's memory (nx2_fps.h).
namespace switch_overlay {
#ifdef __SWITCH__
void start();
void stop();
void frame(uint32_t width, uint32_t height, uint8_t api, uint32_t count = 1);
#else
inline void start() {}
inline void stop() {}
inline void frame(uint32_t, uint32_t, uint8_t, uint32_t = 1) {}
#endif
}
