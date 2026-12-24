// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Modules from GitHub that some games need and the firmware doesn't have.

#pragma once

#include <atomic>
#include <string>

enum {
  MODULE_OK = 0,
  MODULE_UP_TO_DATE,
  MODULE_NO_NET,
  MODULE_NO_RELEASE,
  MODULE_BAD_DATA,
  MODULE_WRITE_FAILED,
  MODULE_CANCELLED,
};

struct ModuleEntry {
  const char *name;
  const char *description;
  const char *repo; // "owner/name" on github.com
  const char *asset; // the file to install, named the same at both ends
  // The branch that has the file, or nullptr when releases have it
  const char *branch;
  const char *directory; // absolute install directory
  // The section of its config.txt for a taiHEN plugin, or nullptr
  const char *taiSection;
};

int modules_count();
const ModuleEntry &modules_entry(int index);

// The release that the launcher has installed: empty for a file from elsewhere.
bool modules_installed(int index);
const char *modules_installed_tag(int index);
void modules_refresh();

// Installs the latest release. Blocks.
int modules_install(int index, const std::atomic_bool *cancel, std::string &error);

const char *modules_error_text(int result);
