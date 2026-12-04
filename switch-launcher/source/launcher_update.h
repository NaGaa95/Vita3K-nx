#pragma once

#include <atomic>
#include <cstdint>
#include <string>

enum class LauncherUpdateState
{
  Idle,
  Checking,
  UpdateAvailable,
  UpToDate,
  Downloading,
  ReadyToInstall,
  Installing,
  Installed,
  Cancelled,
  Error,
};

struct LauncherReleaseInfo
{
  std::string tag;
  std::string name;
  std::string notes;
  std::string pageUrl;
  std::string assetName;
  std::string assetUrl;
  std::string assetDigest;
  std::uint64_t assetSize{};
};

struct LauncherUpdateSnapshot
{
  LauncherUpdateState state{LauncherUpdateState::Idle};
  LauncherReleaseInfo release;
  std::string error;
  std::uint64_t downloaded{};
  std::uint64_t total{};
};

// The progress and cancellation of one download.
struct LauncherTransfer
{
  std::atomic_bool cancel{false};
  std::atomic_uint64_t downloaded{0};
  std::atomic_uint64_t total{0};
};

using LauncherUpdateWakeCallback = void (*)(void *user_data);

const char *LauncherUpdate_BuiltReleaseTag();
bool LauncherUpdate_IsNewer(const std::string &candidate, const std::string &installed);
std::string LauncherUpdate_ResolveLauncherPath(const std::string &path);

bool LauncherUpdate_StartCheck(const std::string &installedTag);
bool LauncherUpdate_StartDownload(const std::string &launcherPath);
bool LauncherUpdate_InstallDownloaded(const std::string &launcherPath);
void LauncherUpdate_Cancel();
void LauncherUpdate_RequestInstallation();
bool LauncherUpdate_ConsumeInstallationRequest();
LauncherUpdateSnapshot LauncherUpdate_GetSnapshot();
void LauncherUpdate_SetWakeCallback(LauncherUpdateWakeCallback callback,
                                    void *user_data = nullptr);
void LauncherUpdate_Shutdown();

bool LauncherUpdate_RecoverInstallation(const std::string &launcherPath, std::string &error);

#ifndef __SWITCH2__
// Downloads the latest release of Vista to
// sdmc:/switch/vista/vista.nro. Blocks; transfer can be read and cancelled from another thread.
bool LauncherUpdate_DownloadVista(LauncherTransfer &transfer, std::string &error);
#endif
