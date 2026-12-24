#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

// The PS Vita firmware: whether the emulated file system has it, and its three files for the emulator's installer.

bool firmware_is_installed();

// The files' names in install/: pre-install firmware, firmware, system data and fonts.
extern const char *const FIRMWARE_PUP_NAMES[3];

// Whether install/ has all three. missing: the names of those that are not there, or are something else.
bool firmware_local_files_present(std::vector<std::string> *missing);

struct FirmwareProgress {
  std::atomic_int file{0};
  std::atomic<std::uint64_t> done{0}, total{0};   // of this file
  std::atomic_bool cancel{false};
};

// Downloads what install/ does not have yet. Blocks. Returns why it failed, or nullptr.
const char *firmware_download(FirmwareProgress &progress);
