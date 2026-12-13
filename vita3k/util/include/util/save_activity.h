// Vita3K emulator project
// Copyright (C) 2026 Vita3K team

#pragma once

// A game writing its saved data (ux0:user, savedata0:). Cheats hold their
// writes while it does, and for two seconds after the last write: a cheat
// writing to memory the save is using froze the whole console in Project Diva f
// (2026-12, on the "do not turn off" screen), and turning cheats off before
// saving was the tester's workaround.
void save_activity_mark();
bool save_activity_recent();
