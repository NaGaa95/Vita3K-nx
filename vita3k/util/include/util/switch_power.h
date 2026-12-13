// Vita3K emulator project
// Copyright (C) 2026 Vita3K team

#pragma once

// sceKernelPowerTick on the Switch. A Vita game calls it to keep the screen from
// dimming and the console awake while nothing is pressed (auto text, movies);
// the Switch's way is the "media playback" state, which video players set. It
// is on while the game's ticks come, and goes a minute after the last one.
void switch_power_tick();
// Each frame: ends the state once the ticks have stopped.
void switch_power_update();
// When the game ends.
void switch_power_release();
