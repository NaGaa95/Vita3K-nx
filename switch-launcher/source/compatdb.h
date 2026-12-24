// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Vita3K's game compatibility database. (The emulator's own reader needs libraries that the launcher doesn't have.)

#pragma once

#include <atomic>
#include <string>

// Mirrors CompatibilityState in vita3k/compat/include/compat/state.h.
enum CompatState {
  COMPAT_UNKNOWN = -1,
  COMPAT_NOTHING = 0,
  COMPAT_BOOTABLE,
  COMPAT_INTRO,
  COMPAT_MENU,
  COMPAT_INGAME_LESS,
  COMPAT_INGAME_MORE,
  COMPAT_PLAYABLE,
};

enum {
  COMPATDB_OK = 0,
  COMPATDB_UP_TO_DATE,
  COMPATDB_NO_NET,
  COMPATDB_BAD_DATA,
  COMPATDB_WRITE_FAILED,
  COMPATDB_CANCELLED,
};

// Reads the file in cacheDir, if there is one.
bool compatdb_load(const std::string &cacheDir);

// Gets a newer one from GitHub, if there is one. Blocks.
int compatdb_update(const std::string &cacheDir, const std::atomic_bool *cancel);

bool compatdb_loaded();
int compatdb_count();

int compatdb_state(const std::string &titleId);
void compatdb_state_color(int state, unsigned char rgb[3]);
