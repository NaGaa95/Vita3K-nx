/* Vita3K launcher -- SDL2 cover-art frontend for the Vita3K Switch port.
 * Scans the installed Vita games (ux0/app/<TITLEID>), shows a cover grid, edits
 * Vita3K config, and chainloads the emulator (Vita3K.nro) with "-r <TITLEID>".
 */
#include <switch.h>
#ifdef __SWITCH2__
#include <nx2_platform.h>
#endif
#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <SDL2/SDL_image.h>

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdint>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <unordered_map>
#include <deque>
#include <iterator>
#include <array>
#include <climits>
#include <string>
#include <string_view>
#include <vector>
#include <algorithm>
#include <functional>
#include <initializer_list>
#include <memory>
#include <atomic>
#include <mutex>
#include <optional>
#include <thread>
#include <condition_variable>
#include <unordered_set>
#include <utility>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "archivescan.h"
#include "compatdb.h"
#include "griddb.h"
#include "tinyxml2.h"
#include "forwarder.h"
#include "file_ops.h"
#include "firmware.h"
#include "modules.h"
#include "launcher_update.h"
#include "localization.h"
#include "storage.h"
#include "lsfg/dll.hpp"
#include "ui_audio.h"
#include "ui_image.h"
#include "ui_kit.h"
#include "ui_text.h"
#include <touch/controller_mapping.h>

// SDL names the buttons after the Xbox's.
#define BTN_CONFIRM  SDL_CONTROLLER_BUTTON_B  // Nintendo A
#define BTN_CANCEL   SDL_CONTROLLER_BUTTON_A  // Nintendo B
#define BTN_X        SDL_CONTROLLER_BUTTON_Y  // Nintendo X
#define BTN_Y        SDL_CONTROLLER_BUTTON_X  // Nintendo Y

// (the emulator has the same folders)
static const char *DATA_DIR    = "sdmc:/switch/vita3k";
static const char *LAUNCHER_INI= "sdmc:/switch/vita3k/launcher.ini"; // launcher's own prefs (sort, griddb key)
static const char *COVERS_DIR  = "sdmc:/switch/vita3k/covers";
static const char *GAMECFG_DIR = "sdmc:/switch/vita3k/gamecfg";      // launcher per-game overrides
static const char *APP_DIR     = "sdmc:/switch/vita3k/vita/ux0/app"; // installed Vita apps (one folder per TITLEID)
static const char *MODULES_DIR = "sdmc:/switch/vita3k/vita/vs0/sys/external"; // decrypted firmware modules the LLE picker lists
static const char *USER_DIR    = "sdmc:/switch/vita3k/vita/ux0/user";        // one directory per Vita user (savedata + trophies)
static const char *CONFIG_YML  = "sdmc:/switch/vita3k/config.yml";   // emulator config, written by the launcher on launch
static const char *CACHE_DIR   = "sdmc:/switch/vita3k/cache";
static const char *INSTALL_DIR = "sdmc:/switch/vita3k/install";
static const char *LSFG_DIR    = "sdmc:/switch/vita3k/lsfg";
static const char *LSFG_DLL_FILE = "sdmc:/switch/vita3k/lsfg/Lossless.dll";
// The folder homebrew with frame generation share: looked in first
static const char *LSFG_SHARED_DLL_FILE = "sdmc:/config/lsfg/Lossless.dll";
static const char *EMU_HOST_DIR= "sdmc:/switch/vita3k/.emu";
#ifdef __SWITCH2__
// The Switch 2 core has names of its own, so one SD card can serve both consoles.
static const char *EMU_NRO     = "sdmc:/switch/vita3k/.emu/Vita3K-NX2.nro";
static const char *EMU_NRO_SRC = "romfs:/emu/Vita3K-NX2.nro";
static const char *EMU_HASH_SRC= "romfs:/emu/Vita3K-NX2.sha256";
#else
static const char *EMU_NRO     = "sdmc:/switch/vita3k/.emu/Vita3K.nro"; // extracted emulator core, chainloaded with "-r <TITLEID>"
static const char *EMU_NRO_SRC = "romfs:/emu/Vita3K.nro";           // emulator bundled inside THIS .nro (self-contained build)
static const char *EMU_HASH_SRC= "romfs:/emu/Vita3K.sha256";        // build-time identity of the bundled emulator
#endif
static const char *INSTALL_TARGET = "sdmc:/switch/vita3k/install_target.txt"; // SD browser writes the picked .pkg path here; emulator reads it on --install
static const char *INSTALL_ZRIF = "sdmc:/switch/vita3k/install_zrif.txt";     // optional typed license key for that package; the installer consumes it once
// The release each build last installed: the two consoles' builds can share one SD card.
#ifdef __SWITCH2__
static const char *INSTALLED_RELEASE_TAG_KEY = "Wrapper/InstalledReleaseTagNX2";
static const char *DRAKO3D_DEFAULT_KEY = "Wrapper/Drako3DDefault";
#else
static const char *INSTALLED_RELEASE_TAG_KEY = "Wrapper/InstalledReleaseTag";
#endif
// Why an update could not be put in place: that happens after the UI has closed, so the next start shows it.
static const char *UPDATE_ERROR_KEY = "Wrapper/UpdateError";
static const char *FRONTEND_REQUEST = "sdmc:/switch/vita3k/.frontend_request"; // one-shot request surviving a clean Application restart

// Files of "Section/Key = value" lines: launcher.ini, and one for a game with settings of its own
struct KV { std::string k, v; };
struct Store {
  std::vector<KV> kv;
  mutable std::unordered_map<std::string,size_t> index;
  mutable size_t indexedSize=SIZE_MAX;
};

static Store g_global;   // launcher.ini
static Store g_game;     // gamecfg/<key>.ini (per-game overrides), or empty
static Store g_titles;   // titles.ini: game key -> user-renamed display title
static Store *g_active = &g_global;
static const char *TITLES_INI = "sdmc:/switch/vita3k/titles.ini";

static std::string trim(const std::string &s) {
  size_t a = s.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return "";
  size_t b = s.find_last_not_of(" \t\r\n");
  return s.substr(a, b - a + 1);
}

// Left by the emulator before it restarts the program: the library, not the shortcut's game again.
static bool consumeFrontendRequest() {
  FILE *f = fopen(FRONTEND_REQUEST, "r");
  if (!f) return false;
  char magic[64] = {0}, action[32] = {0};
  const bool read = fgets(magic,sizeof(magic),f) && fgets(action,sizeof(action),f);
  fclose(f);
  remove(FRONTEND_REQUEST);
  return read && trim(magic)=="VITA3K_FRONTEND_REQUEST_V1" && trim(action)=="launcher";
}
static void ensureStoreIndex(const Store &s){
  if(s.indexedSize==s.kv.size())return;
  s.index.clear();s.index.reserve(s.kv.size());
  for(size_t item=0;item<s.kv.size();item++)s.index[s.kv[item].k]=item;
  s.indexedSize=s.kv.size();
}
static void invalidateStoreIndex(Store &s){s.index.clear();s.indexedSize=SIZE_MAX;}
static const char *storeGet(const Store &s, const char *key, const char *def) {
  ensureStoreIndex(s);const auto found=s.index.find(key);
  return found==s.index.end()?def:s.kv[found->second].v.c_str();
}
static void storeSet(Store &s, const char *key, const char *val) {
  ensureStoreIndex(s);const auto found=s.index.find(key);
  if(found!=s.index.end()){s.kv[found->second].v=val;return;}
  s.kv.push_back({key,val});s.index[s.kv.back().k]=s.kv.size()-1;s.indexedSize=s.kv.size();
}
static void storeRemove(Store &s, const char *key) {
  ensureStoreIndex(s);const auto found=s.index.find(key);if(found==s.index.end())return;
  s.kv.erase(s.kv.begin()+found->second);invalidateStoreIndex(s);
}
static bool storeHas(const Store &s, const char *key) {
  ensureStoreIndex(s);return s.index.find(key)!=s.index.end();
}
static void storeRemovePrefix(Store &s,const char *prefix){
  const size_t length=strlen(prefix);
  s.kv.erase(std::remove_if(s.kv.begin(),s.kv.end(),[&](const KV &entry){
    return entry.k.compare(0,length,prefix)==0;
  }),s.kv.end());
  invalidateStoreIndex(s);
}
static bool recoverAtomicFile(const std::string &path);
static void storeLoad(Store &s, const char *path) {
  s.kv.clear();
  invalidateStoreIndex(s);
  if (!recoverAtomicFile(path)) return;
  FILE *f = fopen(path, "r");
  if (!f) return;
  // (the list of modules has no limit)
  setvbuf(f, nullptr, _IOFBF, 64 * 1024);
  std::string line;
  for (;;) {
    const int c = fgetc(f);
    if (c != EOF && c != '\n') {
      if (line.size() < 64u * 1024) line.push_back(static_cast<char>(c));
      continue;
    }
    const std::string t = trim(line);
    line.clear();
    if (!t.empty() && t[0] != '#' && t[0] != ';' && t[0] != '[') {
      const size_t eq = t.find('=');
      if (eq != std::string::npos) {
        std::string k = trim(t.substr(0, eq)), v = trim(t.substr(eq + 1));
        if (!k.empty()) s.kv.push_back({ k, v });
      }
    }
    if (c == EOF) break;
  }
  fclose(f);
  const char *legacyTouch=storeGet(s,"switch-rear-touch-triggers",nullptr);
  if(legacyTouch){
    if(!storeGet(s,"switch-touch-mode",nullptr))
      storeSet(s,"switch-touch-mode",!strcmp(legacyTouch,"true")?"rear":"off");
    storeRemove(s,"switch-rear-touch-triggers");
  }
  // CPU Boost is gone: a game with nothing else of its own follows the global settings again
  storeRemove(s,"switch-keep-cpu-boost");
}

static bool queryRegularFile(const std::string &path, bool &exists) {
  struct stat st{};
  if (stat(path.c_str(), &st) == 0) {
    exists = true;
    return S_ISREG(st.st_mode);
  }
  exists = false;
  return errno == ENOENT;
}

static bool regularFileExists(const std::string &path) {
  bool exists=false;
  return queryRegularFile(path,exists)&&exists;
}

// As many as the loader has: four from a HOME Menu shortcut, three from the album.
static int allowedCpuCores() {
#ifdef __SWITCH2__
  return nx2CoreCount();
#else
  u64 mask = 0;
  if (R_FAILED(svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)))
    return 3;
  int cores = 0;
  for (int core = 0; core < 4; core++)
    if (mask & (UINT64_C(1) << core)) cores++;
  return cores ? cores : 3;
#endif
}

// A Lossless.dll in Vita3K's own folder moves to the shared one, unless one is there already.
static void shareLsfgDll() {
  if(regularFileExists(LSFG_SHARED_DLL_FILE)||!regularFileExists(LSFG_DLL_FILE))return;
  mkdir("sdmc:/config",0777);
  mkdir("sdmc:/config/lsfg",0777);
  if(rename(LSFG_DLL_FILE,LSFG_SHARED_DLL_FILE)==0)rmdir(LSFG_DIR);
}

// Checked at most once a second: the settings screens ask every frame.
static bool lsfgDllInstalled() {
  static bool installed=false;
  static Uint32 checked=0;
  const Uint32 now=SDL_GetTicks();
  if(!checked||now-checked>=1000){
    installed=regularFileExists(LSFG_SHARED_DLL_FILE)||regularFileExists(LSFG_DLL_FILE);
    checked=now?now:1;
  }
  return installed;
}

// Whether half precision (FP16) does something: Lossless Scaling 3.3 and later have no shaders for it.
static bool lsfgDllHasFp16() {
  static bool has=false;
  static Uint32 checked=0;
  const Uint32 now=SDL_GetTicks();
  if(!checked||now-checked>=1000){
    has=lsfg::dll_has_half_precision(regularFileExists(LSFG_SHARED_DLL_FILE)?LSFG_SHARED_DLL_FILE:LSFG_DLL_FILE);
    checked=now?now:1;
  }
  return has;
}

static bool recoverAtomicFile(const std::string &path) {
  const std::string tmp = path + ".tmp";
  const std::string old = path + ".old";
  bool currentExists = false, oldExists = false, tmpExists = false;
  if (!queryRegularFile(path, currentExists) || !queryRegularFile(old, oldExists) ||
      !queryRegularFile(tmp, tmpExists)) return false;
  if (!currentExists && oldExists) {
    if (rename(old.c_str(), path.c_str()) != 0) return false;
    fsdevCommitDevice("sdmc");
    currentExists = true;
    oldExists = false;
  }
  if (tmpExists && remove(tmp.c_str()) != 0) return false;
  if (currentExists && oldExists && remove(old.c_str()) != 0) return false;
  if (tmpExists || oldExists) fsdevCommitDevice("sdmc");
  return true;
}

static bool replaceAtomic(const std::string &path, const std::string &tmp) {
  const std::string old = path + ".old";
  bool hadCurrent = false, oldExists = false, tmpExists = false;
  if (!queryRegularFile(path, hadCurrent) || !queryRegularFile(old, oldExists) ||
      !queryRegularFile(tmp, tmpExists) || !tmpExists) return false;
  if (oldExists && remove(old.c_str()) != 0) return false;
  if (hadCurrent && rename(path.c_str(), old.c_str()) != 0) return false;
  if (rename(tmp.c_str(), path.c_str()) != 0) {
    if (hadCurrent) {
      rename(old.c_str(), path.c_str());
      fsdevCommitDevice("sdmc");
    }
    return false;
  }
  fsdevCommitDevice("sdmc");
  if (hadCurrent && remove(old.c_str()) == 0) fsdevCommitDevice("sdmc");
  return true;
}

static bool writeAtomicText(const std::string &path, const std::string &text) {
  const std::string tmp = path + ".tmp";
  if (!recoverAtomicFile(path)) return false;
  FILE *f = fopen(tmp.c_str(), "wb");
  if (!f) return false;
  bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
  if (fflush(f) != 0 || fsync(fileno(f)) != 0) ok = false;
  if (fclose(f) != 0) ok = false;
  if (!ok) { remove(tmp.c_str()); return false; }
  if (!replaceAtomic(path, tmp)) { remove(tmp.c_str()); return false; }
  return true;
}

static constexpr std::string_view STORE_HEADER = "# Vita3K launcher\n";
static bool storeSave(Store &s, const char *path) {
  mkdir(DATA_DIR, 0777);
  std::string text(STORE_HEADER);
  for (auto &e : s.kv) text += e.k + " = " + e.v + "\n";
  return writeAtomicText(path, text);
}

// active-store accessors: per-game keys fall back to the global value.
static const char *iniGet(const char *key, const char *def) {
  if (g_active == &g_game)
    return storeHas(g_game,key) ? storeGet(g_game,key,def) : storeGet(g_global,key,def);
  return storeGet(*g_active, key, def);
}
static void iniSet(const char *key, const char *val) { storeSet(*g_active, key, val); }

// The settings' pages. The values are those of config.yml.
enum OType { OT_CHOICE, OT_RANGE, OT_SUBMENU, OT_TEXT, OT_STATUS, OT_MULTI, OT_SHORTCUT };
struct Choice { const char *label, *val; };
struct Opt {
  const char *label;
  const char *key;
  OType type;
  const Choice *ch; int nch;
  int lo, hi, step;
  const char *def;
  int sub;      // OT_SUBMENU target screen
  const char *gateKey;  // if set, this row is greyed + non-adjustable while
  const char *gateOff;  // iniGet(gateKey) == gateOff (e.g. its parent toggle is off)
};
#define O_CHOICE(l,k,c,d)      { l, k, OT_CHOICE, c, (int)(sizeof(c)/sizeof(*c)), 0,0,0, d, 0, nullptr, nullptr }
#define O_RANGE(l,k,lo,hi,s,d) { l, k, OT_RANGE,  nullptr,0, lo,hi,s, d, 0, nullptr, nullptr }
#define O_SUB(l,scr)           { l, nullptr, OT_SUBMENU, nullptr,0, 0,0,0, nullptr, scr, nullptr, nullptr }
#define O_CHOICEG(l,k,c,d,gk,go) { l, k, OT_CHOICE, c, (int)(sizeof(c)/sizeof(*c)), 0,0,0, d, 0, gk, go }
#define O_RANGEG(l,k,lo,hi,s,d,gk,go) { l, k, OT_RANGE, nullptr,0, lo,hi,s, d, 0, gk, go }
#define O_TEXT(l,k,d)          { l, k, OT_TEXT, nullptr,0, 0,0,0, d, 0, nullptr, nullptr }
#define O_STATUS(l,k)           { l, k, OT_STATUS, nullptr,0, 0,0,0, nullptr, 0, nullptr, nullptr }
#define O_MULTIG(l,k,d,gk,go)   { l, k, OT_MULTI, nullptr,0, 0,0,0, d, 0, gk, go }
#define O_SHORTCUT(l,k,d)      { l, k, OT_SHORTCUT, nullptr,0, 0,0,0, d, 0, nullptr, nullptr }

static const Choice C_bool[]     = { {"Off","false"}, {"On","true"} };
static const Choice C_gyroSource[] = { {"Right Joy-Con","right"}, {"Left Joy-Con","left"} };
#ifdef __SWITCH2__
static const Choice C_gamesharePlayer[] = { {"Shared","shared"}, {"Guest only","guest"} };
#endif
static const Choice C_vblank[]   = { {"60 Hz","60"}, {"120 Hz","120"}, {"Screen","0"} };
static const Choice C_boolint[]  = { {"Off","0"}, {"On","1"} };   // int-typed on/off (e.g. psn-signed-in)
static const Choice C_backend[]  = { {DEKO3D_NAME,"Deko3D"}, {"Vulkan (NVK)","Vulkan"}, {"OpenGL (NVC0)","OpenGL"},
                                     {"Zink (OpenGL on NVK)","Zink"}
};
// The core has the same default (config.h)
#define DEFAULT_BACKEND "Deko3D"
static const Choice C_resmult[]  = {
  {"0.5x","0.5"},   {"0.75x","0.75"}, {"1.0x","1.0"},   {"1.25x","1.25"},
  {"1.5x","1.5"},   {"1.75x","1.75"}, {"2.0x","2.0"},   {"2.25x","2.25"},
  {"2.5x","2.5"},   {"2.75x","2.75"}, {"3.0x","3.0"},   {"3.25x","3.25"},
  {"3.5x","3.5"},   {"3.75x","3.75"}, {"4.0x","4.0"},   {"4.25x","4.25"},
  {"4.5x","4.5"},   {"4.75x","4.75"}, {"5.0x","5.0"},
#ifdef __SWITCH2__
  {"5.25x","5.25"}, {"5.5x","5.5"},   {"5.75x","5.75"}, {"6.0x","6.0"},
  {"6.25x","6.25"}, {"6.5x","6.5"},   {"6.75x","6.75"}, {"7.0x","7.0"},
  {"7.25x","7.25"}, {"7.5x","7.5"},   {"7.75x","7.75"}, {"8.0x","8.0"},
#endif
};
static const Choice C_modules[]  = { {"Automatic","0"}, {"Auto + manual","1"}, {"Manual","2"} }; // matches ModulesMode enum
static const Choice C_filter[]   = { {"Nearest","Nearest"}, {"Bilinear","Bilinear"}, {"Bicubic","Bicubic"}, {"FXAA","FXAA"}, {"FSR","FSR"} }; // Vulkan and Deko3D; GL exposes Bilinear/FXAA below
static const Choice C_fsrSharpness[] = {
  {"0.0","0.0"}, {"0.1","0.1"}, {"0.2","0.2"}, {"0.3","0.3"}, {"0.4","0.4"},
  {"0.5","0.5"}, {"0.6","0.6"}, {"0.7","0.7"}, {"0.8","0.8"}, {"0.9","0.9"},
  {"1.0","1.0"}, {"1.1","1.1"}, {"1.2","1.2"}, {"1.3","1.3"}, {"1.4","1.4"},
  {"1.5","1.5"}, {"1.6","1.6"}, {"1.7","1.7"}, {"1.8","1.8"}, {"1.9","1.9"}, {"2.0","2.0"},
};
static const Choice C_aniso[]    = { {"Off","1"}, {"2x","2"}, {"4x","4"}, {"8x","8"}, {"16x","16"} };
#ifdef __SWITCH2__
// (what can't be mapped falls back from External host to Double buffer)
static const Choice C_memmap[]   = { {"External host","external-host"}, {"Double buffer","double-buffer"}, {"Disabled","disabled"} };
#endif
static const Choice C_analog[]   = { {"0.5x","0.5"}, {"1.0x","1.0"}, {"1.5x","1.5"}, {"2.0x","2.0"} };
static const Choice C_reartouch[]= { {"Off","off"}, {"ZL + touchscreen","zl"}, {"ZR + touchscreen","zr"},
  {"ZL switches front / rear","zl-switch"}, {"ZR switches front / rear","zr-switch"}, {"Front and rear together","both"} };
static const Choice C_touchMode[]= { {"Off","off"}, {"Rear preset","rear"}, {"Custom","custom"} };
// Same values, named for the buttons left once L/R and ZL/ZR are swapped.
static const Choice C_reartouchSwap[]= { {"Off","off"}, {"L + touchscreen","zl"}, {"R + touchscreen","zr"},
  {"L switches front / rear","zl-switch"}, {"R switches front / rear","zr-switch"}, {"Front and rear together","both"} };

static bool shouldersSwapped() { return !strcmp(iniGet("switch-swap-shoulders", "false"), "true"); }

static const Choice *optChoices(const Opt &o) {
  return (o.ch == C_reartouch && shouldersSwapped()) ? C_reartouchSwap : o.ch;
}
static const Choice C_vitaface[]= { {"Cross","cross"}, {"Circle","circle"}, {"Triangle","triangle"}, {"Square","square"} };
static const Choice C_sysbtn[]   = { {"Circle","0"}, {"Cross","1"} };  // SCE_SYSTEM_PARAM_ENTER_BUTTON_*
static const Choice C_datefmt[]  = { {"YYYY/MM/DD","0"}, {"DD/MM/YYYY","1"}, {"MM/DD/YYYY","2"} }; // SCE_SYSTEM_PARAM_DATE_FORMAT_*
static const Choice C_timefmt[]  = { {"12-hour","0"}, {"24-hour","1"} };  // SCE_SYSTEM_PARAM_TIME_FORMAT_*
static const Choice C_launcherTheme[] = { {"XMB (PS3)","xmb"}, {"Classic","classic"} };
static const Choice C_launcherRotation[] = { {"0 degrees","0"}, {"90 degrees","1"},
                                             {"180 degrees","2"}, {"270 degrees","3"} };
static const Choice C_launcherLanguage[] = { {"System","system"}, {"English","en"},
  {"Français","fr"}, {"Deutsch","de"}, {"Español","es"}, {"Italiano","it"},
  {"Português","pt"}, {"简体中文","zh-Hans"}, {"繁體中文","zh-Hant"} };
static const Choice C_gridColumns[] = { {"3","3"}, {"4","4"}, {"5","5"}, {"6","6"}, {"7","7"}, {"8","8"} };
static const Choice C_gridRows[] = { {"1","1"}, {"2","2"}, {"3","3"} };
static const Choice C_startPage[] = { {"Recent","recent"}, {"All games","all"}, {"Favorites","favorites"} };
static const Choice C_lsfgModel[] = { {"LSFG 3.1","3"}, {"LSFG 4","4"} };
static const Choice C_lsfgMode[] = { {"Adaptive","adaptive"}, {"Fixed","fixed"} };
static const Choice C_lsfgMult[] = { {"2x","2"}, {"3x","3"}, {"4x","4"} };
static const Choice C_lsfgTarget[] = {
  {"Auto","0"}, {"60 FPS","60"},
#ifdef __SWITCH2__
  {"90 FPS","90"}, {"120 FPS","120"},
#endif
};
static const Choice C_lsfgFlow[] = { {"Quarter","0.25"}, {"Half","0.5"}, {"Full","1"} };
#ifdef __SWITCH2__
#define LSFG_DEFAULT_FLOW "0.5"
#else
#define LSFG_DEFAULT_FLOW "0.25"
#endif
// SCE_SYSTEM_PARAM_LANG_* (0-indexed, matches vita3k util/system.h).
static const Choice C_syslang[]  = {
  {"Japanese","0"}, {"English (US)","1"}, {"French","2"}, {"Spanish","3"}, {"German","4"},
  {"Italian","5"}, {"Dutch","6"}, {"Portuguese","7"}, {"Russian","8"}, {"Korean","9"},
  {"Chinese (Trad.)","10"}, {"Chinese (Simp.)","11"}, {"Finnish","12"}, {"Swedish","13"},
  {"Danish","14"}, {"Norwegian","15"}, {"Polish","16"}, {"Portuguese (BR)","17"},
  {"English (UK)","18"}, {"Turkish","19"},
};

// PerformanceOverlayDetail / PerformanceOverlayPosition (vita3k config.h enums).
static const Choice C_perfdetail[] = {
  {"Minimum","0"}, {"Low","1"}, {"Medium","2"}, {"Maximum","3"},
};
static const Choice C_perfpos[] = {
  {"Top left","0"}, {"Top center","1"}, {"Top right","2"},
  {"Bottom left","3"}, {"Bottom center","4"}, {"Bottom right","5"},
};

enum { SCR_FRAMEGEN, SCR_EMULATION, SCR_GRAPHICS, SCR_AUDIO, SCR_SYSTEM, SCR_NETWORK, SCR_CONTROLLER, SCR_TOUCH, SCR_COUNT };

static const Opt S_framegen[] = {
  O_CHOICE("LSFG", "switch-lsfg-enabled", C_bool, "false"),
  O_STATUS("Lossless.dll", "lsfg-dll"),
  O_CHOICEG("Model", "switch-lsfg-model", C_lsfgModel,
            "3", "switch-lsfg-enabled", "false"),
  O_CHOICEG("Mode", "switch-lsfg-mode", C_lsfgMode,
            "adaptive", "switch-lsfg-enabled", "false"),
  O_CHOICEG("Multiplier", "switch-lsfg-multiplier", C_lsfgMult,
            "2", "switch-lsfg-enabled", "false"),
  O_CHOICEG("Adaptive target", "switch-lsfg-target-fps", C_lsfgTarget,
            "0", "switch-lsfg-enabled", "false"),
  O_CHOICEG("Flow resolution", "switch-lsfg-flow-scale", C_lsfgFlow,
            LSFG_DEFAULT_FLOW, "switch-lsfg-enabled", "false"),
  O_CHOICEG("Performance mode", "switch-lsfg-performance", C_bool,
            "true", "switch-lsfg-enabled", "false"),
#ifdef __SWITCH2__
  O_CHOICEG("Half-precision FP16", "switch-lsfg-fp16", C_bool,
            "false", "switch-lsfg-enabled", "false"),
  O_CHOICEG("120 Hz Docked Mode", "switch-lsfg-120hz", C_bool,
            "false", "switch-lsfg-enabled", "false"),
#endif
  O_CHOICE("MAKO Scaler", "switch-mako-scaler", C_bool, "false"),
  O_RANGEG("MAKO sharpness", "switch-mako-sharpness", 0, 100, 5,
           "50", "switch-mako-scaler", "false"),
  O_CHOICE("MAKO SMAA", "switch-mako-smaa", C_bool, "false"),
};

#ifdef __SWITCH2__
// GameShare (Minus on a game): the other console plays with this one, or alone. The core gets it as an
// argument, not through config.yml.
static constexpr char GAMESHARE_PLAYER_KEY[]="switch-gameshare-player";
#endif

static const Opt S_emulation[] = {
  O_CHOICE("Modules mode",      "modules-mode",  C_modules, "0"),
  O_MULTIG("Manual module list", "lle-modules",  "", "modules-mode", "0"),
  O_CHOICE("CPU optimisations", "cpu-opt",       C_bool,    "true"),
  O_CHOICE("Hardware video decoding", "switch-hardware-video", C_bool, "false"),
  O_CHOICE("Accurate thread scheduling", "accurate-thread-scheduling", C_bool, "false"),
  O_STATUS("Allowed CPU cores", "cpu-cores"),
  O_RANGE("File loading delay (ms)", "file-loading-delay", 0, 30, 1, "0"),
};
static const Opt S_graphics[] = {
  O_CHOICE("Renderer",                "backend-renderer",            C_backend, DEFAULT_BACKEND),
  O_CHOICE("GL Thread",               "switch-gl-thread",            C_bool,    "true"),
  O_CHOICE("Resolution scale",        "resolution-multiplier",      C_resmult, "1.0"),
#ifdef __SWITCH2__   // (the core has its own values for these on the first Switch)
  O_CHOICE("Memory mapping",          "memory-mapping",             C_memmap,  "external-host"),
  O_CHOICE("Texture cache",           "texture-cache",              C_bool,    "true"),
  O_CHOICE("Shader cache",            "shader-cache",               C_bool,    "true"),
#endif
  O_CHOICE("High accuracy",           "high-accuracy",              C_bool,    "false"),
  O_CHOICE("Full-precision shaders",  "force-full-precision",       C_bool,    "false"),
  O_CHOICE("Screen filter",           "screen-filter",              C_filter,  "Bilinear"),
  O_CHOICE("FSR sharpness",           "fsr-sharpness",              C_fsrSharpness, "0.8"),
  O_CHOICE("Stretch to screen",       "stretch_the_display_area",   C_bool,    "false"),
  O_CHOICE("VSync",                   "v-sync",                     C_bool,    "true"),
  O_CHOICE("Anisotropic filtering",   "anisotropic-filtering",      C_aniso,   "1"),
  O_CHOICE("Disable surface sync",    "disable-surface-sync",       C_bool,    "true"),
  O_CHOICE("Async pipeline compile",  "async-pipeline-compilation", C_bool,    "true"),
  O_CHOICE("Show compiling shaders",  "show-compile-shaders",       C_bool,    "true"),
  O_CHOICE("Direct SPIR-V",           "spirv-shader",               C_bool,    "false"),
  O_CHOICE("Import textures",         "import-textures",            C_bool,    "false"),
  O_CHOICE("Export textures",         "export-textures",            C_bool,    "false"),
  O_CHOICE("Export as PNG",           "export-as-png",              C_bool,    "true"),
  O_CHOICE("Vblank rate",             "vblank-rate",                C_vblank,  "60"),
  O_CHOICE("Performance overlay",     "performance-overlay",          C_bool,       "false"),
  O_CHOICE("Overlay detail",          "performance-overlay-detail",   C_perfdetail, "0"),
  O_CHOICE("Overlay position",        "performance-overlay-position", C_perfpos,    "0"),
};
static const Opt S_audio[] = {
  O_RANGE ("Audio volume",      "audio-volume",  0, 100, 5, "100"),
  O_CHOICE("NGS audio support", "ngs-enable",    C_bool,    "true"),
};
static const Opt S_system[] = {
  O_CHOICE("System language",   "sys-lang",        C_syslang, "1"),
  O_CHOICE("Enter button",      "sys-button",      C_sysbtn,  "1"),
  O_CHOICE("Date format",       "sys-date-format", C_datefmt, "2"),
  O_CHOICE("Time format",       "sys-time-format", C_timefmt, "0"),
  O_CHOICE("PS TV mode",        "pstv-mode",       C_bool,    "false"),
};
static const Opt S_network[] = {
  O_CHOICE("HTTP enable",              "http-enable",            C_bool,      "true"),
  O_RANGE ("HTTP timeout attempts",    "http-timeout-attempts",  0, 200,  5,  "50"),
  O_RANGE ("HTTP timeout sleep (ms)",  "http-timeout-sleep-ms",  0, 1000, 50, "100"),
  O_RANGE ("HTTP read-end attempts",   "http-read-end-attempts", 0, 100,  5,  "10"),
  O_RANGE ("HTTP read-end sleep (ms)", "http-read-end-sleep-ms", 0, 2000, 50, "250"),
  O_CHOICE("PSN signed in",            "psn-signed-in",          C_boolint,   "0"),
  O_CHOICE("Skip PSN network check",   "netcheck-offline",       C_bool,      "false"),
  O_RANGE ("Ad-hoc address index",     "adhoc-addr",             0, 16,   1,  "0"),
};
static const Opt S_controller[] = {
  O_CHOICE("Disable motion",      "disable-motion",               C_bool,      "false"),
  O_CHOICEG("Gyro source",        "switch-gyro-source",           C_gyroSource, "right", "disable-motion", "true"),
  O_CHOICE("Stick sensitivity",   "controller-analog-multiplier", C_analog,    "1.0"),
  O_RANGE ("Stick deadzone (%)",  "switch-stick-deadzone",        0, 40, 2,    "15"),
  O_CHOICE("Swap L/R with ZL/ZR", "switch-swap-shoulders",         C_bool,      "false"),
#ifdef __SWITCH2__
  O_CHOICE("GameShare player",    GAMESHARE_PLAYER_KEY,           C_gamesharePlayer, "shared"),
#endif
  O_SUB("Touch controls", SCR_TOUCH),
  O_CHOICE("Switch A maps to",    "switch-button-a",              C_vitaface,  "circle"),
  O_CHOICE("Switch B maps to",    "switch-button-b",              C_vitaface,  "cross"),
  O_CHOICE("Switch X maps to",    "switch-button-x",              C_vitaface,  "triangle"),
  O_CHOICE("Switch Y maps to",    "switch-button-y",              C_vitaface,  "square"),
};
static const Opt S_touch[] = {
  O_CHOICE("Button mapping", "switch-touch-mode", C_touchMode, "rear"),
  O_TEXT("Edit touch points", "switch-touch-bindings", ""),
  O_CHOICE("Rear touch modifier", "switch-rear-touch", C_reartouch, "zl"),
  O_SHORTCUT("Virtual mouse shortcut", "switch-pointer-shortcut", "ls+rs"),
};

// (these are not in config.yml)
static const Opt S_launcher[] = {
  O_CHOICE("Language",          "Wrapper/Language",       C_launcherLanguage, "system"),
  O_CHOICE("Theme",             "Wrapper/Theme",          C_launcherTheme, "xmb"),
  O_CHOICE("Launcher rotation", "Wrapper/LauncherRotation", C_launcherRotation, "0"),
  O_CHOICE("Start page",        "Wrapper/StartPage",      C_startPage,     "recent"),
  O_CHOICE("Games per row",     "Wrapper/GridColumns",    C_gridColumns,   "5"),
  O_CHOICE("Rows per page",     "Wrapper/GridRows",       C_gridRows,      "2"),
  O_CHOICE("Show game titles",  "Wrapper/ShowGameTitles", C_bool,          "true"),
  O_CHOICE("Show region flags", "Wrapper/ShowRegionFlags", C_bool,         "true"),
  O_CHOICE("Show custom settings badges", "Wrapper/ShowCustomSettingsBadges", C_bool, "true"),
  O_CHOICE("Show compatibility badges", "Wrapper/ShowCompatBadges", C_bool, "true"),
  O_CHOICE("UI animations",     "Wrapper/UiAnimations",   C_bool,          "true"),
  O_CHOICE("Sound effects",     "Wrapper/UiSounds",       C_bool,          "true"),
#ifdef __SWITCH2__
  O_CHOICE("Joy-Con mouse",     "Wrapper/JoyConMouse",    C_bool,          "true"),
#endif
  O_CHOICE("Check updates at boot", "Wrapper/CheckUpdatesOnStartup", C_bool, "true"),
  O_TEXT("SteamGridDB API key", "Wrapper/SteamGridDBKey", ""),
};
struct Screen { const char *title; const Opt *opts; int n; };
static const Screen g_screens[SCR_COUNT] = {
  { "Frame Generation",  S_framegen,   (int)(sizeof(S_framegen)/sizeof(Opt)) },
  { "Emulation",         S_emulation,  (int)(sizeof(S_emulation)/sizeof(Opt)) },
  { "GPU / Graphics",    S_graphics,   (int)(sizeof(S_graphics)/sizeof(Opt)) },
  { "Audio",             S_audio,      (int)(sizeof(S_audio)/sizeof(Opt)) },
  { "System",            S_system,     (int)(sizeof(S_system)/sizeof(Opt)) },
  { "Network",           S_network,    (int)(sizeof(S_network)/sizeof(Opt)) },
  { "Controller",        S_controller, (int)(sizeof(S_controller)/sizeof(Opt)) },
  { "Touch controls",    S_touch,      (int)(sizeof(S_touch)/sizeof(Opt)) },
};

// Every option of the active store gets the value that its page shows.
static void commitAll() {
  for (int s = 0; s < SCR_COUNT; s++)
    for (int i = 0; i < g_screens[s].n; i++) {
      const Opt &o = g_screens[s].opts[i];
      if (o.key && (o.type == OT_CHOICE || o.type == OT_RANGE || o.type == OT_TEXT || o.type == OT_MULTI || o.type == OT_SHORTCUT)) {
        // Both consoles share launcher.ini and default to different LSFG flows: keep it unset until chosen.
        if (!strcmp(o.key, "switch-lsfg-flow-scale") && !storeHas(*g_active, o.key)) continue;
        std::string v = iniGet(o.key, o.def);
        iniSet(o.key, v.c_str());
      }
    }
}

// Effective launch settings: per-game override > global > default.
static std::vector<KV> buildEffectiveSettings(const std::string &gameKey) {
  Store perGame;
  if (!gameKey.empty()) {
    const std::string path = std::string(GAMECFG_DIR) + "/" + gameKey + ".ini";
    storeLoad(perGame, path.c_str());
    // The core leaves out its own fixes for a game that has this file. Until 1.5.2 just looking at the settings made one.
    if (perGame.kv.empty()) remove(path.c_str());
  }
  std::vector<KV> out;
  for (int s = 0; s < SCR_COUNT; s++)
    for (int i = 0; i < g_screens[s].n; i++) {
      const Opt &o = g_screens[s].opts[i];
      if (!o.key || o.type == OT_STATUS) continue;
#ifdef __SWITCH2__
      if (strcmp(o.key,GAMESHARE_PLAYER_KEY)==0) continue;
#endif
      const char *v = nullptr;
      for (auto &e : perGame.kv)  if (e.k == o.key) { v = e.v.c_str(); break; }
      if (!v) for (auto &e : g_global.kv) if (e.k == o.key) { v = e.v.c_str(); break; }
      out.push_back({ o.key, v ? v : (o.def ? o.def : "") });
    }
  const auto backend = std::find_if(out.begin(), out.end(), [](const KV &e){ return e.k == "backend-renderer"; });
  if (backend != out.end() && backend->v != "Vulkan" && backend->v != "Deko3D") {
    for (const char *k : { "switch-lsfg-enabled", "switch-mako-scaler", "switch-mako-smaa" }) {
      const auto it = std::find_if(out.begin(), out.end(), [k](const KV &e){ return e.k == k; });
      if (it != out.end()) it->v = "false";
    }
    const auto filter = std::find_if(out.begin(), out.end(), [](const KV &e){ return e.k == "screen-filter"; });
    if (filter != out.end() && filter->v != "Bilinear" && filter->v != "FXAA")
      filter->v = "Bilinear";
  }
  if (backend == out.end() || (backend->v != "Zink" && backend->v != "OpenGL")) {
    const auto spirv = std::find_if(out.begin(), out.end(), [](const KV &e){ return e.k == "spirv-shader"; });
    if (spirv != out.end()) spirv->v = "false";
  }
  return out;
}

static std::vector<std::string> splitCsv(const std::string &value);

// config.yml, which the emulator reads. What it doesn't have gets the emulator's default.
static bool writeConfigYml(const std::vector<KV> &eff) {
  std::string text = "# Written by the Vita3K launcher\n";
  std::string modules;
  for (auto &e : eff) {
    if (e.k == "lle-modules") { modules = e.v; continue; }
    if (e.k == "switch-touch-bindings") {
      text += e.k + ": '" + (e.v.empty()?std::string{}:
        touch_mapping::serialize(touch_mapping::parse_bindings(e.v))) + "'\n";
      continue;
    }
    text += e.k + ": " + e.v + "\n";
  }
  // (anything but a sequence makes yaml-cpp throw, and Vita3K then ignores the whole file)
  text += "lle-modules: [";
  bool firstModule = true;
  for (const std::string &name : splitCsv(modules)) {
    if (!firstModule) text += ", ";
    text += "\"" + name + "\"";
    firstModule = false;
  }
  text += "]\n";
  // (the default mapping)
  text += "controller-binds: []\ncontroller-axis-binds: []\n";
  // (without a value, this would throw as well)
  const std::string selectedUser = storeGet(g_global, "Wrapper/UserId", "");
  if (!selectedUser.empty())
    text += "user-id: " + selectedUser + "\n";
  // Release builds keep the SD card clean: no log file at all.
  text += "log-level: 5\nfile-logging: false\n";
  return writeAtomicText(CONFIG_YML, text);
}

static SDL_Window   *g_win = nullptr;
static SDL_Renderer *g_ren = nullptr;
static SDL_Texture  *g_logo = nullptr;
static int SW = 1280, SH = 720;
static int g_outputW = 1280, g_outputH = 720;
static float g_uiScale = 1.0f;
static bool g_presentVsync = false;
static int g_launcherRotation = 0;
static bool g_launcherPortrait = false;
static SDL_Texture *g_uiTarget = nullptr;
static bool g_romfsReady = false;
static bool g_sdlReady = false;
static bool g_ttfReady = false;
static bool g_imgReady = false;
static bool g_plReady = false;
static bool g_networkReady = false;

static std::atomic_bool g_storageWorkerCancel{false};
static std::thread g_storageWorker;
static std::string g_launcherNroPath;
static bool g_directForwarderBoot=false;
static std::string g_updateNoticeTag;
static std::string g_updateNotifiedTag;
static Uint32 g_updateNoticeUntil=0;
static Uint32 g_redrawUntil=0;
static bool g_updateInstallExitRequested=false;
static std::string g_toastMessage;
static Uint32 g_toastUntil=0;
static void drawToastOverlay();

static bool configureLauncherOrientation(int rotation) {
  if(!g_ren || g_outputW<1 || g_outputH<1) return false;
  if(rotation<0||rotation>3) rotation=0;
  const bool portrait=(rotation&1)!=0;
  const int targetWidth=portrait?g_outputH:g_outputW;
  const int targetHeight=portrait?g_outputW:g_outputH;
  SDL_Texture *target=nullptr;
  if(rotation){
    int width=0,height=0;
    if(g_uiTarget) SDL_QueryTexture(g_uiTarget,nullptr,nullptr,&width,&height);
    target=width==targetWidth&&height==targetHeight?g_uiTarget:
      SDL_CreateTexture(g_ren,SDL_PIXELFORMAT_RGBA8888,SDL_TEXTUREACCESS_TARGET,targetWidth,targetHeight);
    if(!target) return false;
    SDL_SetTextureBlendMode(target,SDL_BLENDMODE_NONE);
  }
  if(SDL_SetRenderTarget(g_ren,target)!=0){
    if(target&&target!=g_uiTarget) SDL_DestroyTexture(target);
    return false;
  }
  if(g_uiTarget&&g_uiTarget!=target) SDL_DestroyTexture(g_uiTarget);
  g_uiTarget=target;
  g_launcherRotation=rotation;
  g_launcherPortrait=portrait;
  SW=portrait?720:1280;
  SH=portrait?1280:720;
  g_uiScale=std::min(g_outputW/1280.0f,g_outputH/720.0f);
  SDL_RenderSetViewport(g_ren,nullptr);
  SDL_RenderSetScale(g_ren,g_uiScale,g_uiScale);
  ui::SetOutput((float)SW,(float)SH,g_uiScale);
  return true;
}

#ifdef __SWITCH2__
// --- Joy-Con mouse (Switch 2): the merged Nmouse pointer drives a cursor; a click is sent as an SDL finger.
static constexpr SDL_FingerID JOYCON_MOUSE_FINGER=0x4A434D53;
static constexpr Uint32 JOYCON_MOUSE_SHOWN_MS=4000;
static std::atomic_int g_mouseX{-1},g_mouseY{-1};
static std::atomic<Uint32> g_mouseMovedAt{0};
static std::atomic_bool g_mouseDown{false},g_mouseStop{false};
static std::thread g_mouseThread;
static Uint32 g_mouseWakeEvent=(Uint32)-1;

static bool joyConMouseInUse(){
  return g_mouseDown.load(std::memory_order_relaxed)||
         (g_mouseMovedAt.load(std::memory_order_relaxed)&&
          SDL_GetTicks()-g_mouseMovedAt.load(std::memory_order_relaxed)<JOYCON_MOUSE_SHOWN_MS);
}

// Inverse of touchUiPoint.
static void joyConMouseFinger(int x,int y,float &normalizedX,float &normalizedY){
  const float ux=std::clamp((float)x/std::max(1,SW),0.f,1.f),uy=std::clamp((float)y/std::max(1,SH),0.f,1.f);
  switch(g_launcherRotation){
    case 1: normalizedX=1.f-uy; normalizedY=ux; break;
    case 2: normalizedX=1.f-ux; normalizedY=1.f-uy; break;
    case 3: normalizedX=uy; normalizedY=1.f-ux; break;
    default: normalizedX=ux; normalizedY=uy; break;
  }
}

static void pushJoyConMouseFinger(Uint32 type,int x,int y){
  SDL_Event event{};
  event.type=type;
  event.tfinger.timestamp=SDL_GetTicks();
  event.tfinger.touchId=JOYCON_MOUSE_FINGER;
  event.tfinger.fingerId=JOYCON_MOUSE_FINGER;
  joyConMouseFinger(x,y,event.tfinger.x,event.tfinger.y);
  event.tfinger.pressure=type==SDL_FINGERUP?0.f:1.f;
  SDL_PushEvent(&event);
}

static void joyConMouseThread(){
  if(R_FAILED(hidInitializeNmouse(nullptr,0,std::max(1,SW),std::max(1,SH),HidNmousePointerType_Default))) return;
  hidSetMergedNmouseSourceTypes(HidNmouseType_JoyLeft|HidNmouseType_JoyRight|HidNmouseType_StandardMouse);
  int rangeW=SW,rangeH=SH,lastX=-1,lastY=-1;
  u64 lastSample=0;
  Uint32 lastWake=0;
  bool hideWakeSent=true;
  while(!g_mouseStop.load(std::memory_order_acquire)){
    if(SW!=rangeW||SH!=rangeH){
      rangeW=SW;rangeH=SH;
      hidSetNmousePointerRanges(std::max(1,rangeW),std::max(1,rangeH));
    }
    HidNmouseHandle handle{};
    HidNmouseState state{};
    size_t total=0;
    const bool present=R_SUCCEEDED(hidGetMergedNmouseHandle(&handle))&&
                       R_SUCCEEDED(hidGetNmouseStates(handle,&state,1,&total))&&total;
    if(present&&state.sampling_number!=lastSample){
      lastSample=state.sampling_number;
      const int x=std::clamp((int)state.x,0,std::max(0,rangeW-1)),y=std::clamp((int)state.y,0,std::max(0,rangeH-1));
      const bool moved=lastX>=0&&(x!=lastX||y!=lastY);
      const bool held=(state.buttons&HidMouseButton_Left)!=0;
      const bool wasDown=g_mouseDown.load(std::memory_order_relaxed);
      const Uint32 now=SDL_GetTicks();
      if(moved){
        g_mouseMovedAt.store(now?now:1,std::memory_order_relaxed);
        hideWakeSent=false;
      }
      g_mouseX.store(x,std::memory_order_relaxed);
      g_mouseY.store(y,std::memory_order_relaxed);
      // A click counts only while the cursor shows: L/ZL and R/ZR stay shoulder buttons for a Joy-Con in hand.
      if(held&&!wasDown&&joyConMouseInUse()){
        g_mouseDown.store(true,std::memory_order_relaxed);
        pushJoyConMouseFinger(SDL_FINGERDOWN,x,y);
      } else if(!held&&wasDown){
        g_mouseDown.store(false,std::memory_order_relaxed);
        pushJoyConMouseFinger(SDL_FINGERUP,x,y);
      } else if(wasDown&&moved){
        pushJoyConMouseFinger(SDL_FINGERMOTION,x,y);
      }
      // A static screen sleeps until an SDL event: wake it to draw the cursor where it went.
      if(moved&&g_mouseWakeEvent!=(Uint32)-1&&now-lastWake>=16){
        SDL_Event wake{}; wake.type=g_mouseWakeEvent; SDL_PushEvent(&wake);
        lastWake=now;
      }
      lastX=x;lastY=y;
    }
    // Wake once more when the cursor times out, so a static screen erases it.
    if(!hideWakeSent&&!joyConMouseInUse()&&g_mouseWakeEvent!=(Uint32)-1){
      SDL_Event wake{}; wake.type=g_mouseWakeEvent; SDL_PushEvent(&wake);
      hideWakeSent=true;
    }
    svcSleepThread(present?4000000ULL:50000000ULL);
  }
  hidFinalizeNmouse();
}

// While the cursor is in use, L/R/ZL/ZR only click.
static int SDLCALL joyConMouseEventFilter(void*,SDL_Event *event){
  if(!joyConMouseInUse()) return 1;
  if((event->type==SDL_CONTROLLERBUTTONDOWN||event->type==SDL_CONTROLLERBUTTONUP)&&
     (event->cbutton.button==SDL_CONTROLLER_BUTTON_LEFTSHOULDER||event->cbutton.button==SDL_CONTROLLER_BUTTON_RIGHTSHOULDER))
    return 0;
  if(event->type==SDL_CONTROLLERAXISMOTION&&
     (event->caxis.axis==SDL_CONTROLLER_AXIS_TRIGGERLEFT||event->caxis.axis==SDL_CONTROLLER_AXIS_TRIGGERRIGHT))
    return 0;
  return 1;
}

static void startJoyConMouse(){
  if(g_mouseThread.joinable()) return;
  if(g_mouseWakeEvent==(Uint32)-1){
    g_mouseWakeEvent=SDL_RegisterEvents(1);
    // Once: SDL_SetEventFilter drops the queued events, and the filter passes everything while the mouse is off.
    SDL_SetEventFilter(joyConMouseEventFilter,nullptr);
  }
  g_mouseStop.store(false,std::memory_order_release);
  g_mouseThread=std::thread(joyConMouseThread);
}

static void stopJoyConMouse(){
  if(!g_mouseThread.joinable()) return;
  g_mouseStop.store(true,std::memory_order_release);
  g_mouseThread.join();
  g_mouseDown.store(false,std::memory_order_relaxed);
  g_mouseMovedAt.store(0,std::memory_order_relaxed);
  g_mouseX.store(-1,std::memory_order_relaxed);
}

static void drawJoyConMouseCursor(){
  const int x=g_mouseX.load(std::memory_order_relaxed),y=g_mouseY.load(std::memory_order_relaxed);
  if(x<0||!joyConMouseInUse()) return;
  SDL_RenderSetClipRect(g_ren,nullptr);
  const float fx=(float)x,fy=(float)y;
  const SDL_Color edge={20,24,32,235},fill={250,252,255,255};
  const SDL_Vertex outline[]={{{fx-1.5f,fy-2.5f},edge,{0,0}},{{fx-1.5f,fy+21.f},edge,{0,0}},{{fx+16.f,fy+15.5f},edge,{0,0}}};
  const SDL_Vertex arrow[]={{{fx,fy},fill,{0,0}},{{fx,fy+17.f},fill,{0,0}},{{fx+12.5f,fy+13.f},fill,{0,0}}};
  SDL_RenderGeometry(g_ren,nullptr,outline,3,nullptr,0);
  SDL_RenderGeometry(g_ren,nullptr,arrow,3,nullptr,0);
}
#endif

static void presentUi() {
  drawToastOverlay();
#ifdef __SWITCH2__
  drawJoyConMouseCursor();
#endif
  if(!g_uiTarget){ SDL_RenderPresent(g_ren); return; }
  SDL_RenderSetClipRect(g_ren,nullptr);
  SDL_SetRenderTarget(g_ren,nullptr);
  SDL_RenderSetScale(g_ren,1.0f,1.0f);
  SDL_SetRenderDrawColor(g_ren,0,0,0,255);
  SDL_RenderClear(g_ren);
  SDL_Rect destination=(g_launcherRotation&1)
      ? SDL_Rect{(g_outputW-g_outputH)/2,(g_outputH-g_outputW)/2,g_outputH,g_outputW}
      : SDL_Rect{0,0,g_outputW,g_outputH};
  SDL_RenderCopyEx(g_ren,g_uiTarget,nullptr,&destination,g_launcherRotation*90.0,nullptr,SDL_FLIP_NONE);
  SDL_RenderPresent(g_ren);
  SDL_SetRenderTarget(g_ren,g_uiTarget);
  SDL_RenderSetScale(g_ren,g_uiScale,g_uiScale);
}

enum class LauncherTheme { Xmb, Classic };
static LauncherTheme g_launcherTheme = LauncherTheme::Xmb;
static bool g_uiAnimations = true;
static bool g_showGameTitles = true;
static bool g_showRegionFlags = true;
static bool g_showCustomSettingsBadges = true;
static bool g_showCompatBadges = true;
static int g_gridColumns = 5;
static int g_gridRows = 2;
static SDL_Texture *g_glowTexture = nullptr;
// The hints at the bottom, as touch targets. Every page starts without any.
static std::vector<std::pair<SDL_FRect,int>> g_footHits;

static constexpr SDL_Color COL_BG = { 0, 8, 16, 255 };
static SDL_FRect pixelAlignedRect(int x,int y,int w,int h){
  float sx=1,sy=1; if(g_ren) SDL_RenderGetScale(g_ren,&sx,&sy);
  if(sx<=0) sx=1;
  if(sy<=0) sy=1;
  const float left=std::round(x*sx),top=std::round(y*sy);
  return {left/sx,top/sy,(std::round((x+w)*sx)-left)/sx,(std::round((y+h)*sy)-top)/sy};
}
static void fillRect(int x,int y,int w,int h, SDL_Color c){
  if(w<=0||h<=0)return;
  const SDL_FRect rect=pixelAlignedRect(x,y,w,h);
  SDL_SetRenderDrawColor(g_ren,c.r,c.g,c.b,c.a);SDL_RenderFillRectF(g_ren,&rect);
}

static void applyLauncherAppearance() {
  const char *theme = storeGet(g_global, "Wrapper/Theme", "xmb");
  const bool classic = !strcmp(theme, "classic");
  if(!classic && strcmp(theme,"xmb"))storeSet(g_global,"Wrapper/Theme","xmb");
  g_launcherTheme = classic ? LauncherTheme::Classic : LauncherTheme::Xmb;
  g_uiAnimations = strcmp(storeGet(g_global, "Wrapper/UiAnimations", "true"), "false") != 0;
  g_showGameTitles = strcmp(storeGet(g_global, "Wrapper/ShowGameTitles", "true"), "false") != 0;
  g_showRegionFlags = strcmp(storeGet(g_global, "Wrapper/ShowRegionFlags", "true"), "false") != 0;
  g_showCustomSettingsBadges =
      strcmp(storeGet(g_global, "Wrapper/ShowCustomSettingsBadges", "true"), "false") != 0;
  g_showCompatBadges = strcmp(storeGet(g_global, "Wrapper/ShowCompatBadges", "true"), "false") != 0;
  g_gridColumns = std::max(3, std::min(8, atoi(storeGet(g_global, "Wrapper/GridColumns", "5"))));
  g_gridRows = std::max(1, std::min(3, atoi(storeGet(g_global, "Wrapper/GridRows", "2"))));
#ifdef __SWITCH2__
  if(strcmp(storeGet(g_global, "Wrapper/JoyConMouse", "true"), "false") != 0) startJoyConMouse();
  else stopJoyConMouse();
#endif
  int requestedRotation=atoi(storeGet(g_global,"Wrapper/LauncherRotation","0"));
  if(requestedRotation<0||requestedRotation>3) requestedRotation=0;
  if(g_ren && requestedRotation!=g_launcherRotation && !configureLauncherOrientation(requestedRotation)){
    storeSet(g_global,"Wrapper/LauncherRotation","0");
    configureLauncherOrientation(0);
  }

  ui::SetAnimations(g_uiAnimations);
}

static void ensureGlowTexture() {
  if (g_glowTexture || !g_ren) return;
  constexpr int size=256;
  SDL_Surface *surface=SDL_CreateRGBSurfaceWithFormat(0,size,size,32,SDL_PIXELFORMAT_RGBA32);
  if(!surface) return;
  if(SDL_LockSurface(surface)==0){
    for(int y=0;y<size;y++){
      auto *row=(Uint32*)((Uint8*)surface->pixels+y*surface->pitch);
      for(int x=0;x<size;x++){
        float dx=(x-(size-1)*0.5f)/(size*0.5f),dy=(y-(size-1)*0.5f)/(size*0.5f);
        float distance=sqrtf(dx*dx+dy*dy);
        float strength=distance>=1.f?0.f:1.f-distance;
        Uint8 alpha=(Uint8)(255.f*strength*strength);
        row[x]=SDL_MapRGBA(surface->format,255,255,255,alpha);
      }
    }
    SDL_UnlockSurface(surface);
    g_glowTexture=SDL_CreateTextureFromSurface(g_ren,surface);
    if(g_glowTexture) SDL_SetTextureBlendMode(g_glowTexture,SDL_BLENDMODE_BLEND);
  }
  SDL_FreeSurface(surface);
}

static bool hasAnimatedBackground() { return g_launcherTheme==LauncherTheme::Xmb; }

static void drawGlow(float x,float y,float radius,Uint8 red,Uint8 green,Uint8 blue,Uint8 alpha) {
  int diameter=(int)(SH*radius);
  SDL_Rect destination={(int)(SW*x)-diameter/2,(int)(SH*y)-diameter/2,diameter,diameter};
  SDL_SetTextureColorMod(g_glowTexture,red,green,blue);
  SDL_SetTextureAlphaMod(g_glowTexture,alpha);
  SDL_RenderCopy(g_ren,g_glowTexture,nullptr,&destination);
}

static Uint8 blendChannel(Uint8 first,Uint8 second,float amount) {
  return (Uint8)(first+(second-first)*std::clamp(amount,0.f,1.f));
}

static float xmbWaveY(float x,float time,float center,float amplitude,float frequency,float slope,float phase) {
  const float primary=sinf(x*6.2831853f*frequency+phase+time*0.115f);
  const float detail=sinf(x*6.2831853f*(frequency*2.07f)+phase*0.61f-time*0.072f);
  return center+slope*(x-0.5f)+amplitude*(primary+detail*0.24f);
}

// Triangle strips: SDL draws a scaled line one rectangle per pixel.
static void drawXmbRibbon(float time,float center,float amplitude,float frequency,float slope,float phase,
                          int halfWidth,SDL_Color color) {
  // Rows from the centre line to each edge; alpha falls off as (1 - d)^1.45.
  constexpr int pointCount=121, rows=8;
  static std::array<SDL_Vertex,pointCount*(2*rows+1)> vertices;
  static std::array<int,(pointCount-1)*2*rows*6> indices;
  static bool indicesReady=false;
  if(!indicesReady){
    int index=0;
    for(int row=0;row<2*rows;row++)
      for(int point=0;point<pointCount-1;point++){
        const int a=row*pointCount+point,b=a+1,c=a+pointCount,d=c+1;
        for(const int corner:{a,b,c,c,b,d}) indices[index++]=corner;
      }
    indicesReady=true;
  }
  std::array<float,pointCount> xs{},ys{};
  for(int point=0;point<pointCount;point++){
    const float x=(float)point/(pointCount-1);
    xs[point]=x*SW;
    ys[point]=xmbWaveY(x,time,center,amplitude,frequency,slope,phase)*SH;
  }
  int vertex=0;
  for(int row=-rows;row<=rows;row++){
    const float distance=(float)std::abs(row)/rows;
    const Uint8 alpha=(Uint8)(color.a*powf(std::max(0.f,1.f-distance),1.45f));
    const float offset=(float)row/rows*(halfWidth+0.5f);
    for(int point=0;point<pointCount;point++)
      vertices[vertex++]={{xs[point],ys[point]+offset},{color.r,color.g,color.b,alpha},{0,0}};
  }
  SDL_RenderGeometry(g_ren,nullptr,vertices.data(),(int)vertices.size(),indices.data(),(int)indices.size());
}

static void drawXmbFilament(float time,float center,float amplitude,float frequency,float slope,float phase,
                            SDL_Color color) {
  constexpr int pointCount=161;
  std::array<SDL_Vertex,pointCount*2> vertices{};
  std::array<int,(pointCount-1)*6> indices{};
  for(int point=0;point<pointCount;point++){
    const float x=(float)point/(pointCount-1);
    const float px=x*SW,py=xmbWaveY(x,time,center,amplitude,frequency,slope,phase)*SH;
    vertices[point*2]={{px,py-0.5f},color,{0,0}};
    vertices[point*2+1]={{px,py+0.5f},color,{0,0}};
  }
  for(int point=0;point<pointCount-1;point++){
    const int a=point*2,b=a+1,c=a+2,d=a+3;
    const int base=point*6;
    indices[base]=a;indices[base+1]=c;indices[base+2]=b;
    indices[base+3]=b;indices[base+4]=c;indices[base+5]=d;
  }
  SDL_RenderGeometry(g_ren,nullptr,vertices.data(),(int)vertices.size(),indices.data(),(int)indices.size());
}

static void drawXmbSparkles(float time) {
  for(int index=0;index<42;index++){
    float x=fmodf(index*0.618034f+time*(0.0022f+(index%5)*0.00045f),1.08f)-0.04f;
    float y=xmbWaveY(x,time,0.585f,0.095f,0.91f,0.075f,0.4f)+
            (fmodf(index*0.413f,1.f)-0.5f)*0.31f;
    float pulse=0.5f+0.5f*sinf(time*(0.55f+(index%7)*0.08f)+index*1.731f);
    Uint8 alpha=(Uint8)(28.f+pulse*(index%9==0?142.f:82.f));
    int px=(int)(x*SW),py=(int)(y*SH);
    fillRect(px,py,index%9==0?3:2,index%9==0?3:2,(SDL_Color){220,246,255,alpha});
    if(index%9==0&&pulse>0.55f){
      SDL_SetRenderDrawColor(g_ren,235,251,255,(Uint8)(alpha*0.62f));
      SDL_RenderDrawLine(g_ren,px-5,py+1,px+7,py+1);
      SDL_RenderDrawLine(g_ren,px+1,py-5,px+1,py+7);
    }
  }
}

static void drawXmbBackground(float time) {
  const SDL_Color top={8,51,104,255},middle={12,82,139,255},bottom={6,39,82,255};
  constexpr int bands=72;
  for(int band=0;band<bands;band++){
    float y=(band+0.5f)/bands;
    SDL_Color color{};
    if(y<0.52f){
      float amount=y/0.52f;
      color={blendChannel(top.r,middle.r,amount),blendChannel(top.g,middle.g,amount),blendChannel(top.b,middle.b,amount),255};
    } else {
      float amount=(y-0.52f)/0.48f;
      color={blendChannel(middle.r,bottom.r,amount),blendChannel(middle.g,bottom.g,amount),blendChannel(middle.b,bottom.b,amount),255};
    }
    int y0=band*SH/bands,y1=(band+1)*SH/bands;
    fillRect(0,y0,SW,y1-y0,color);
  }
  if(g_glowTexture){
    drawGlow(0.10f,0.43f,1.18f,55,157,255,32);
    drawGlow(0.84f,0.38f,0.92f,41,112,228,24);
  }
  drawXmbRibbon(time,0.655f,0.082f,0.78f,-0.105f,2.15f,std::max(12,SH/18),(SDL_Color){63,166,255,31});
  drawXmbRibbon(time,0.575f,0.074f,0.96f,0.080f,0.35f,std::max(10,SH/25),(SDL_Color){189,235,255,26});
  drawXmbRibbon(time,0.605f,0.049f,1.28f,-0.025f,3.82f,std::max(5,SH/54),(SDL_Color){230,250,255,36});
  for(int trace=0;trace<9;trace++){
    float offset=(trace-4)*0.009f;
    drawXmbFilament(time,0.588f+offset,0.083f+trace*0.0017f,0.91f,0.052f,
                    0.62f+trace*0.19f,(SDL_Color){202,241,255,(Uint8)(18+trace%3*8)});
  }
  drawXmbFilament(time,0.578f,0.073f,0.96f,0.080f,0.35f,(SDL_Color){243,253,255,136});
  drawXmbSparkles(time);
}

static void drawClassicBackground();

static void drawGradient(const SDL_Rect &rect,SDL_Color first,SDL_Color last,bool horizontal=false){
  const float x=(float)rect.x,y=(float)rect.y,w=(float)rect.w,h=(float)rect.h;
  const SDL_Vertex vertices[]={{{x,y},first,{0,0}},{{x+w,y},horizontal?last:first,{0,0}},
    {{x,y+h},horizontal?first:last,{0,0}},{{x+w,y+h},last,{0,0}}};
  const int indices[]={0,1,2,2,1,3};
  SDL_RenderGeometry(g_ren,nullptr,vertices,4,indices,6);
}

static void clearUiBackground(){
  g_footHits.clear();
  SDL_RenderSetClipRect(g_ren,nullptr);
  SDL_SetRenderDrawColor(g_ren,COL_BG.r,COL_BG.g,COL_BG.b,255);SDL_RenderClear(g_ren);
  if(g_launcherTheme==LauncherTheme::Classic){drawClassicBackground();return;}
  ensureGlowTexture();
  drawXmbBackground(g_uiAnimations?SDL_GetTicks()/1000.f:0.f);
  if(g_glowTexture){SDL_SetTextureColorMod(g_glowTexture,255,255,255);SDL_SetTextureAlphaMod(g_glowTexture,255);}
}

static void downloadAllCovers();
static void downloadCompatibilityDatabase();
static bool ensureDirectory(const char *path);
static const char *tr(const char *text){return LauncherLocalization::Translate(text?text:"").data();}
static std::string uiText(const char *text);
static void toast(const char *msg);
static void toastStatic(const char *msg);
static void modalMessage(const char *title, const std::vector<std::string> &lines);
static void modalMessageStatic(const char *title,std::initializer_list<const char*> lines);
// danger is what Yes does, if that can't be undone. It's red, and isn't selected at first.
static bool confirmBox(const char *title, const std::vector<std::string> &lines,const char *danger=nullptr);
static bool confirmBoxStatic(const char *title,std::initializer_list<const char*> lines,const char *danger=nullptr);
static bool promptText(const char *header, const char *initial, char *out, size_t outSize);
static bool promptTextAdvanced(const char *header,const char *initial,char *out,size_t outSize,
                               bool password,bool allowEmpty,const char *subText=nullptr,const char *guideText=nullptr);

// What popups are drawn over: the page that opened them, without its hints.
static std::function<void()> g_page;
struct PageScope {
  explicit PageScope(std::function<void()> draw) : previous(std::exchange(g_page,std::move(draw))) {}
  ~PageScope(){ g_page=std::move(previous); }
  PageScope(const PageScope&)=delete;
  PageScope &operator=(const PageScope&)=delete;
  std::function<void()> previous;
};

// The settings while they're open: their categories, beside the page of the selected one.
struct Rail {
  std::vector<ui::Category> categories;   // with their English names
  std::string detail;
  std::function<void(int)> info;
  int selected=0;
  bool focused=true;   // the categories have the cursor, and not the page
  int depth=0;         // how many pages are open in the category
  int jump=-1;         // the category to show next
  bool left=false;     // the settings close
};
static Rail *g_rail=nullptr;
static bool railLeaving(){ return g_rail&&(g_rail->jump>=0||g_rail->left); }
// A page that can be open in the settings.
struct SettingsPage {
  SettingsPage(){ if(g_rail) ++g_rail->depth; }
  ~SettingsPage(){ if(g_rail) --g_rail->depth; }
  SettingsPage(const SettingsPage&)=delete;
  SettingsPage &operator=(const SettingsPage&)=delete;
};

static int dropdown(const SDL_FRect &row,const char *const *labels,int count,int current,
                    bool localizeChoices=false);
static void beginScreenFx();
static void firmwareSetupFlow();
static void setupScreen();
static void runUpdateScreen();
static std::string launcherUpdateStatusText();
static SDL_Texture *g_flag[4] = { nullptr, nullptr, nullptr, nullptr }; // [1]=US [2]=EU [3]=JP
static void fillCircle(int cx,int cy,int r,SDL_Color c){
  SDL_SetRenderDrawColor(g_ren,c.r,c.g,c.b,c.a);
  for(int dy=-r;dy<=r;dy++){ int dx=(int)(sqrt((double)(r*r-dy*dy))+0.5); SDL_RenderDrawLine(g_ren,cx-dx,cy+dy,cx+dx,cy+dy); }
}
static SDL_Texture *makeFlagTex(int region,int W,int H){
  SDL_Texture *t=SDL_CreateTexture(g_ren,SDL_PIXELFORMAT_RGBA8888,SDL_TEXTUREACCESS_TARGET,W,H);
  if(!t) return nullptr;
  SDL_SetTextureBlendMode(t,SDL_BLENDMODE_BLEND);
  SDL_Texture *previous=SDL_GetRenderTarget(g_ren);
  float scaleX=1.0f,scaleY=1.0f;SDL_RenderGetScale(g_ren,&scaleX,&scaleY);
  SDL_SetRenderTarget(g_ren,t);
  SDL_RenderSetScale(g_ren,1.0f,1.0f);
  SDL_SetRenderDrawColor(g_ren,0,0,0,0); SDL_RenderClear(g_ren);
  if(region==3){                                   // Japan: white field + red disc
    fillRect(0,0,W,H,(SDL_Color){245,245,245,255});
    fillCircle(W/2,H/2,H*30/100,(SDL_Color){188,0,45,255});
  } else if(region==1){                            // USA: stripes + blue canton
    for(int i=0;i<7;i++) fillRect(0,i*H/7,W,H/7+1,(i%2)?(SDL_Color){235,235,235,255}:(SDL_Color){178,34,52,255});
    fillRect(0,0,W*2/5,(H*4)/7,(SDL_Color){45,50,110,255});
    for(int ry=0;ry<2;ry++)for(int cc=0;cc<3;cc++) fillRect(5+cc*(W*2/5-8)/3,4+ry*8,2,2,(SDL_Color){255,255,255,255});
  } else if(region==2){                            // Europe: blue + ring of stars
    fillRect(0,0,W,H,(SDL_Color){0,51,153,255});
    for(int i=0;i<12;i++){ double a=i*6.28318/12.0; int sx=W/2+(int)(cos(a)*W*0.30), sy=H/2+(int)(sin(a)*H*0.32);
      fillRect(sx-1,sy-1,2,2,(SDL_Color){255,204,0,255}); }
  }
  SDL_SetRenderTarget(g_ren,previous);
  SDL_RenderSetScale(g_ren,scaleX,scaleY);
  return t;
}
static void makeFlags(){ g_flag[1]=makeFlagTex(1,36,24); g_flag[2]=makeFlagTex(2,36,24); g_flag[3]=makeFlagTex(3,36,24); }

// The language's font, at the output's resolution.
static bool loadUiFonts(){
  if(!g_plReady||!ui::OpenFonts(g_ren,LauncherLocalization::CurrentLanguage(),g_uiScale)) return false;
  ui::SetOutput((float)SW,(float)SH,g_uiScale);
  return true;
}
struct FootItem { const char *button; const char *label; };

// Returns where the hints can start.
static float drawLauncherMark(){
  if(!g_logo) return ui::Margin();
  const SDL_FRect rect{ui::Margin(),SH-76.f,54,54};
  ui::Picture(g_logo,rect,12,true);
  return rect.x+rect.w+24;
}

static void drawFooterHints(const std::vector<FootItem> &items){
  std::vector<ui::Hint> hints;
  for(const FootItem &item:items) hints.push_back({item.button,tr(item.label)});
  const auto boxes=ui::DrawHints(hints,drawLauncherMark(),SH-34.f);
  g_footHits.clear();
  for(size_t index=0;index<items.size();index++){
    const std::string_view button=items[index].button;
    const int pressed=button=="A"?(int)BTN_CONFIRM:button=="B"?(int)BTN_CANCEL:button=="X"?(int)BTN_X:
                      button=="Y"?(int)BTN_Y:button=="+"?(int)SDL_CONTROLLER_BUTTON_START:
                      button=="-"?(int)SDL_CONTROLLER_BUTTON_BACK:-1;
    if(pressed>=0) g_footHits.push_back({boxes[index],pressed});
  }
}

#ifdef __SWITCH2__
// Minus on a game: it starts with a GameShare session
static bool g_gameShareRequested=false;
#endif

static bool pressFooterButton(int x,int y){
  for(const auto &[box,button]:g_footHits){
    if(!ui::Contains(box,(float)x,(float)y)) continue;
    SDL_Event press{}; press.type=SDL_CONTROLLERBUTTONDOWN;
    press.cbutton.button=(Uint8)button;
    return SDL_PushEvent(&press)==1;
  }
  return false;
}
// --- touchscreen gestures (handheld). devkitPro SDL2 emits SDL_FINGER* as 0..1 coords; xSW/SH = pixels.
enum TouchKind { TOUCH_NONE, TOUCH_TAP, TOUCH_SWIPE_L, TOUCH_SWIPE_R, TOUCH_SCROLL_UP, TOUCH_SCROLL_DOWN };
struct TouchG {
  bool active=false, vertical=false;
  SDL_FingerID fid=0;
  float x0=0,y0=0,lastY=0;
  Uint32 t0=0;
};
static TouchG g_touch;
static int g_touchScrollSteps=1;
static void touchUiPoint(float normalizedX,float normalizedY,float &x,float &y){
  switch(g_launcherRotation){
    case 1: x=normalizedY*SW; y=(1.0f-normalizedX)*SH; break;
    case 2: x=(1.0f-normalizedX)*SW; y=(1.0f-normalizedY)*SH; break;
    case 3: x=(1.0f-normalizedY)*SW; y=normalizedX*SH; break;
    default: x=normalizedX*SW; y=normalizedY*SH; break;
  }
}
static TouchKind touchFeed(const SDL_Event &e,int *ox,int *oy){
  const int TAP_MOVE=26, SWIPE_DX=90, SCROLL_STEP=30; const Uint32 TAP_MS=400;
  if(e.type==SDL_FINGERDOWN){
    if(g_touch.active && SDL_GetTicks()-g_touch.t0 < 2000) return TOUCH_NONE;
    g_touch.active=true; g_touch.vertical=false; g_touch.fid=e.tfinger.fingerId;
    touchUiPoint(e.tfinger.x,e.tfinger.y,g_touch.x0,g_touch.y0);
    g_touch.lastY=g_touch.y0; g_touch.t0=SDL_GetTicks();
  } else if(e.type==SDL_FINGERMOTION && g_touch.active && e.tfinger.fingerId==g_touch.fid){
    float ux=0,uy=0; touchUiPoint(e.tfinger.x,e.tfinger.y,ux,uy);
    float dx=ux-g_touch.x0, dy=uy-g_touch.y0;
    if(!g_touch.vertical && fabsf(dy)>TAP_MOVE && fabsf(dy)>fabsf(dx)*1.15f) g_touch.vertical=true;
    if(g_touch.vertical){
      float step=uy-g_touch.lastY;
      if(fabsf(step)>=SCROLL_STEP){
        g_touchScrollSteps=std::min(6,std::max(1,(int)(fabsf(step)/SCROLL_STEP)));
        g_touch.lastY=uy;
        if(ox) *ox=(int)ux;
        if(oy) *oy=(int)uy;
        return step<0?TOUCH_SCROLL_UP:TOUCH_SCROLL_DOWN;
      }
    }
  } else if(e.type==SDL_FINGERUP && g_touch.active && e.tfinger.fingerId==g_touch.fid){
    g_touch.active=false;
    float ux=0,uy=0; touchUiPoint(e.tfinger.x,e.tfinger.y,ux,uy);
    float dx=ux-g_touch.x0, dy=uy-g_touch.y0;
    Uint32 dt=SDL_GetTicks()-g_touch.t0;
    if(ox) *ox=(int)ux;
    if(oy) *oy=(int)uy;
    if(g_touch.vertical || (fabsf(dy)>=55 && fabsf(dy)>fabsf(dx)*1.15f)){
      float remaining=uy-g_touch.lastY;
      if(fabsf(remaining)<18 && g_touch.vertical) return TOUCH_NONE;
      g_touchScrollSteps=std::min(6,std::max(1,(int)(fabsf(g_touch.vertical?remaining:dy)/SCROLL_STEP)));
      return (g_touch.vertical?remaining:dy)<0?TOUCH_SCROLL_UP:TOUCH_SCROLL_DOWN;
    }
    if(fabsf(dx)>=SWIPE_DX && fabsf(dx)>fabsf(dy)*1.5f) return dx<0?TOUCH_SWIPE_L:TOUCH_SWIPE_R;
    if(fabsf(dx)<=TAP_MOVE && fabsf(dy)<=TAP_MOVE && dt<=TAP_MS)
      return pressFooterButton((int)ux,(int)uy)?TOUCH_NONE:TOUCH_TAP;
  }
  return TOUCH_NONE;
}

static bool touchScrollList(TouchKind kind,int &sel,int &top,int count,int visible){
  if((kind!=TOUCH_SCROLL_UP && kind!=TOUCH_SCROLL_DOWN) || count<=0) return false;
  const int previous=sel;
  int delta=(kind==TOUCH_SCROLL_UP?1:-1)*g_touchScrollSteps;
  sel=std::max(0,std::min(count-1,sel+delta));
  if(sel<top) top=sel;
  if(sel>=top+visible) top=sel-visible+1;
  if(top<0) top=0;
  if(sel!=previous) uiAudioPlay(UiSound::Navigate);
  return true;
}

static bool g_stickXLatched=false, g_stickYLatched=false;
static char stickNav(const SDL_Event &e){
  const int TH=18000, DZ=8000;
  if(e.type!=SDL_CONTROLLERAXISMOTION) return 0;
  if(e.caxis.axis==SDL_CONTROLLER_AXIS_LEFTX){
    if(!g_stickXLatched && e.caxis.value<-TH){ g_stickXLatched=true; return 'L'; }
    if(!g_stickXLatched && e.caxis.value> TH){ g_stickXLatched=true; return 'R'; }
    if(e.caxis.value>-DZ && e.caxis.value<DZ) g_stickXLatched=false;
  } else if(e.caxis.axis==SDL_CONTROLLER_AXIS_LEFTY){
    if(!g_stickYLatched && e.caxis.value<-TH){ g_stickYLatched=true; return 'U'; }
    if(!g_stickYLatched && e.caxis.value> TH){ g_stickYLatched=true; return 'D'; }
    if(e.caxis.value>-DZ && e.caxis.value<DZ) g_stickYLatched=false;
  }
  return 0;
}
static void pumpStick(const SDL_Event &e){
  char n=stickNav(e); if(!n) return;
  SDL_Event s; memset(&s,0,sizeof(s));
  s.type=SDL_CONTROLLERBUTTONDOWN;
  s.cbutton.button = n=='U'?SDL_CONTROLLER_BUTTON_DPAD_UP : n=='D'?SDL_CONTROLLER_BUTTON_DPAD_DOWN
                   : n=='L'?SDL_CONTROLLER_BUTTON_DPAD_LEFT : SDL_CONTROLLER_BUTTON_DPAD_RIGHT;
  SDL_PushEvent(&s);
}

static SDL_GameController *g_pad=nullptr;
static bool g_exitRequested=false;
static int g_navHeld=0;
static Uint32 g_navSince=0,g_navLast=0;
static Uint32 g_lastUiActivity=0;
static std::deque<SDL_Event> g_pendingEvents;
static void pumpCoverDecodeResults();
static void cancelQueuedCoverDecodes();

// While one exists the console doesn't go to sleep by itself: that would cut off the network and USB drives.
struct StayAwake {
  StayAwake(){ if(!count++) appletSetMediaPlaybackState(true); }
  ~StayAwake(){ if(!--count) appletSetMediaPlaybackState(false); }
  StayAwake(const StayAwake&)=delete;
  StayAwake &operator=(const StayAwake&)=delete;
  static inline int count=0;
};

// Wakes the UI loop, which waits for events, from a worker thread.
static void wakeUi() {
  if(!g_sdlReady) return;
  SDL_Event wake{};
  wake.type=SDL_USEREVENT;
  SDL_PushEvent(&wake);
}
static void storageStatusWake(void*){ wakeUi(); }

static void openController(int index) {
  if (!g_pad && index >= 0 && SDL_IsGameController(index))
    g_pad = SDL_GameControllerOpen(index);
}

static void closeController() {
  if (!g_pad) return;
  SDL_GameControllerClose(g_pad);
  g_pad = nullptr;
  g_stickXLatched = g_stickYLatched = false;
  g_navHeld = 0;
  g_navSince = g_navLast = 0;
}

static void reloadArtwork();

// Docking and undocking change the output's size.
static void handleOutputSizeChange() {
  if(!g_ren||!g_win) return;
  int width=0,height=0;
  SDL_GetWindowSize(g_win,&width,&height);
  if(width<1||height<1||(width==g_outputW&&height==g_outputH)) return;
  // (while a render target is bound, SDL tells that one's size)
  SDL_Texture *previous=SDL_GetRenderTarget(g_ren);
  if(previous) SDL_SetRenderTarget(g_ren,nullptr);
  const int queried=SDL_GetRendererOutputSize(g_ren,&width,&height);
  if(previous) SDL_SetRenderTarget(g_ren,previous);
  if(queried!=0||width<1||height<1||(width==g_outputW&&height==g_outputH)) return;
  g_outputW=width; g_outputH=height;
  if(!configureLauncherOrientation(g_launcherRotation)) return;
  loadUiFonts();
  reloadArtwork();
  g_footHits.clear();
  g_touch={};
  g_redrawUntil=SDL_GetTicks()+220;
}

static bool beginUiFrame() {
  if (g_exitRequested) return false;
  if (!appletMainLoop()) {
    g_exitRequested = true;
    return false;
  }
  handleOutputSizeChange();
  if(g_pad&&!SDL_GameControllerGetAttached(g_pad)) closeController();
  pumpCoverDecodeResults();
  ui::BeginFrame();
  return true;
}

static int keyboardNavigationButton(SDL_Keycode key) {
  switch(key){
    case SDLK_RETURN: case SDLK_KP_ENTER: return BTN_CONFIRM;
    case SDLK_ESCAPE: return BTN_CANCEL;
    case SDLK_UP: return SDL_CONTROLLER_BUTTON_DPAD_UP;
    case SDLK_DOWN: return SDL_CONTROLLER_BUTTON_DPAD_DOWN;
    case SDLK_LEFT: return SDL_CONTROLLER_BUTTON_DPAD_LEFT;
    case SDLK_RIGHT: return SDL_CONTROLLER_BUTTON_DPAD_RIGHT;
    case SDLK_PAGEUP: return SDL_CONTROLLER_BUTTON_LEFTSHOULDER;
    case SDLK_PAGEDOWN: return SDL_CONTROLLER_BUTTON_RIGHTSHOULDER;
    case SDLK_s: return BTN_Y;
    case SDLK_F1: return BTN_X;
    case SDLK_SPACE: return SDL_CONTROLLER_BUTTON_START;
    default: return -1;
  }
}

static bool pollUiEvent(SDL_Event &event) {
  auto nextEvent=[&](){
    if(!g_pendingEvents.empty()){
      event=g_pendingEvents.front();
      g_pendingEvents.pop_front();
      return true;
    }
    return SDL_PollEvent(&event)==1;
  };
  while (nextEvent()) {
    g_lastUiActivity=SDL_GetTicks();
    if (event.type == SDL_QUIT) {
      g_exitRequested = true;
      continue;
    }
    if (event.type == SDL_CONTROLLERDEVICEADDED) {
      openController(event.cdevice.which);
      continue;
    }
    if (event.type == SDL_CONTROLLERDEVICEREMOVED) {
      if (g_pad) {
        SDL_Joystick *joystick = SDL_GameControllerGetJoystick(g_pad);
        if (joystick && SDL_JoystickInstanceID(joystick) == event.cdevice.which)
          closeController();
      }
      continue;
    }
    if(event.type==SDL_KEYDOWN){
      int button=keyboardNavigationButton(event.key.keysym.sym);
      if(button>=0){
        SDL_Event press{};
        press.type=SDL_CONTROLLERBUTTONDOWN;
        press.cbutton.button=(Uint8)button;
        SDL_PushEvent(&press);
      }
    }
    if (event.type == SDL_CONTROLLERBUTTONDOWN) {
      switch (event.cbutton.button) {
        case BTN_CONFIRM: uiAudioPlay(UiSound::Confirm); break;
        case BTN_CANCEL: uiAudioPlay(UiSound::Back); break;
        case SDL_CONTROLLER_BUTTON_DPAD_UP:
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
        case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:
        case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:
          uiAudioPlay(UiSound::Navigate); break;
        default: break;
      }
    }
    return true;
  }
  return false;
}

// Until the next frame is due. When nothing moves: until something happens, or for redrawAfter ms if that isn't 0.
static void waitForNextFrame(bool forceAnimation=false,int redrawAfter=0) {
  if(g_exitRequested){
    svcSleepThread(10'000'000);   // (what still runs only waits for its worker)
    return;
  }
  if(SDL_HasEvents(SDL_FIRSTEVENT,SDL_LASTEVENT)) return;
  static Uint32 lastFrame=0;
  for(;;){
    const Uint32 now=SDL_GetTicks();
    const bool moving=forceAnimation||!SDL_TICKS_PASSED(now,g_redrawUntil)||ui::Moving()||now-g_lastUiActivity<240||
                      g_navHeld!=0||g_touch.active;
    const bool background=g_uiAnimations&&hasAnimatedBackground();
    if(moving&&g_presentVsync) break;
    const bool toastVisible=!g_toastMessage.empty()&&!SDL_TICKS_PASSED(now,g_toastUntil);
    // When only the background moves, 30 FPS are enough.
    int timeout=moving?16:background?std::max(1,33-(int)(now-lastFrame)):redrawAfter?std::min(250,redrawAfter):250;
    if(toastVisible) timeout=std::clamp((int)(g_toastUntil-now),1,timeout);
    SDL_Event event{};
    if(SDL_WaitEventTimeout(&event,timeout)==1){ g_pendingEvents.push_back(event); break; }
    if(moving||background||redrawAfter) break;
    if(toastVisible&&SDL_TICKS_PASSED(SDL_GetTicks(),g_toastUntil)) break;
    if(!appletMainLoop()){ g_exitRequested=true; break; }
  }
  lastFrame=SDL_GetTicks();
}

static void navRepeat(bool useStick=true){
  if(!g_pad) return;
  const int TH=18000;
  int dir=0;
  if(SDL_GameControllerGetButton(g_pad,SDL_CONTROLLER_BUTTON_DPAD_UP)   || (useStick&&SDL_GameControllerGetAxis(g_pad,SDL_CONTROLLER_AXIS_LEFTY)<-TH)) dir=SDL_CONTROLLER_BUTTON_DPAD_UP;
  else if(SDL_GameControllerGetButton(g_pad,SDL_CONTROLLER_BUTTON_DPAD_DOWN) || (useStick&&SDL_GameControllerGetAxis(g_pad,SDL_CONTROLLER_AXIS_LEFTY)> TH)) dir=SDL_CONTROLLER_BUTTON_DPAD_DOWN;
  else if(SDL_GameControllerGetButton(g_pad,SDL_CONTROLLER_BUTTON_DPAD_LEFT)  || (useStick&&SDL_GameControllerGetAxis(g_pad,SDL_CONTROLLER_AXIS_LEFTX)<-TH)) dir=SDL_CONTROLLER_BUTTON_DPAD_LEFT;
  else if(SDL_GameControllerGetButton(g_pad,SDL_CONTROLLER_BUTTON_DPAD_RIGHT) || (useStick&&SDL_GameControllerGetAxis(g_pad,SDL_CONTROLLER_AXIS_LEFTX)> TH)) dir=SDL_CONTROLLER_BUTTON_DPAD_RIGHT;
  Uint32 now=SDL_GetTicks();
  if(dir!=g_navHeld){ g_navHeld=dir; g_navSince=now; g_navLast=now; return; }
  if(!dir) return;
  const Uint32 DELAY=360, RATE=85;
  if(now-g_navSince<DELAY || now-g_navLast<RATE) return;
  g_navLast=now;
  SDL_Event s; memset(&s,0,sizeof(s)); s.type=SDL_CONTROLLERBUTTONDOWN; s.cbutton.button=(Uint8)dir;
  SDL_PushEvent(&s);
}

struct Game {
  std::string path;      // full sdmc path of the app dir (ux0/app/<TITLEID>)
  std::string title;     // display title from param.sfo / SteamGridDB search term
  std::string key;       // == title_id (cover + gamecfg key)
  std::string title_id;  // Vita title id, the app folder name (e.g. "PCSB00180")
  std::string iconPath;  // sce_sys/icon0.png (cover fallback)
  SDL_Texture *cover = nullptr;
  Uint32 coverAt = 0;   // when the texture was decoded -> brief fade-in on the grid
  Uint64 coverUse = 0;  // LRU stamp; only a bounded working set stays decoded
  Uint64 coverRequest = 0;
  bool coverQueued = false;
  bool triedCover = false;
  SDL_Texture *background=nullptr;
  Uint64 backgroundUse=0,backgroundRequest=0;
  bool backgroundQueued=false,triedBackground=false;
  bool hasCfg = false;  // a gamecfg/<key>.ini exists (shows a marker)
  bool hasCover = false;  // a cover of its own, and not only its icon
  int region = 0;       // 0 unknown, 1 US, 2 EU, 3 JP (detected once at scan)
  long long played = 0; // last-played sequence -> "recently played" sort
  long long metadataSize = 0;
  long long metadataModified = 0;
  std::string metadataTitle;
  bool metadataChanged = false;
};
static void releaseGameArtwork(Game &game){
  if(game.cover) SDL_DestroyTexture(game.cover);
  if(game.background) SDL_DestroyTexture(game.background);
  game.cover=game.background=nullptr;
}

static std::vector<Game> g_games;
static std::vector<Game*> g_visibleGames;
static std::unordered_set<std::string> g_favoriteGames;
struct Collection { std::string name; std::unordered_set<std::string> members; };
static std::vector<Collection> g_collections;
static std::string g_searchQuery;
static int g_libraryFilter=0;
enum class LibraryView { Recent, All, Favorites };
static LibraryView g_libraryView=LibraryView::All;
static bool g_settingsFocused=false,g_libraryEmptyShown=false;
static std::array<float,3> g_libraryTabOpen{0,1,0};
static Uint32 g_libraryAnimationTick=0;
static std::array<std::string,3> g_librarySelections;
static std::array<bool,2> g_libraryTriggers{};
static constexpr size_t BACKGROUND_CACHE_LIMIT=4;
static std::string g_backgroundTarget,g_backgroundCurrent,g_backgroundPrevious;
static Uint32 g_backgroundSince=0;
static Uint64 g_coverUseSerial = 0;
static constexpr size_t COVER_CACHE_LIMIT = 64;

static Store g_recent;   // recent.ini: game key -> last-played sequence number
static const char *RECENT_INI = "sdmc:/switch/vita3k/recent.ini";

static std::string foldedKey(std::string value){
  std::transform(value.begin(),value.end(),value.begin(),[](unsigned char c){return (char)tolower(c);});
  return value;
}

static void rebuildVisibleGames(){
  g_visibleGames.clear();
  const std::string query=foldedKey(g_searchQuery);
  for(Game &game:g_games){
    bool allowed=g_libraryFilter==0 ||
      (g_libraryFilter==1&&g_favoriteGames.find(game.key)!=g_favoriteGames.end());
    if(g_libraryFilter>=2){const size_t index=(size_t)(g_libraryFilter-2);
      allowed=index<g_collections.size()&&
        g_collections[index].members.find(game.key)!=g_collections[index].members.end();}
    if(allowed&&!query.empty())allowed=foldedKey(game.title).find(query)!=std::string::npos||
      foldedKey(game.title_id).find(query)!=std::string::npos;
    if(g_libraryView==LibraryView::Recent&&game.played<=0)allowed=false;
    if(g_libraryView==LibraryView::Favorites&&!g_favoriteGames.count(game.key))allowed=false;
    if(allowed)g_visibleGames.push_back(&game);
  }
  if(g_libraryView==LibraryView::Recent){
    std::stable_sort(g_visibleGames.begin(),g_visibleGames.end(),[](const Game *left,const Game *right){return left->played>right->played;});
    return;
  }
  // Covers and icons get pages of their own, the larger group first.
  const auto covers=std::count_if(g_visibleGames.begin(),g_visibleGames.end(),[](const Game *game){return game->hasCover;});
  const bool coversFirst=covers*2>=(std::ptrdiff_t)g_visibleGames.size();
  std::stable_partition(g_visibleGames.begin(),g_visibleGames.end(),[&](const Game *game){return game->hasCover==coversFirst;});
}

static Game *visibleGame(int index){
  return index>=0&&index<(int)g_visibleGames.size()?g_visibleGames[index]:nullptr;
}
// Where the cursor starts: on the game played last.
static int lastPlayedIndex(){
  int best=0;
  for(int index=1;index<(int)g_visibleGames.size();index++)
    if(g_visibleGames[index]->played>g_visibleGames[best]->played) best=index;
  return best;
}

static int visibleIndexForKey(const std::string &key){
  for(size_t i=0;i<g_visibleGames.size();i++)if(g_visibleGames[i]->key==key)return (int)i;
  return 0;
}

static int libraryTabCount(){ return 3; }
static int libraryTabIndex(){ return (int)g_libraryView; }
static void selectLibraryTab(int tab,int &selection){
  if(Game *game=visibleGame(selection)) g_librarySelections[libraryTabIndex()]=game->key;
  tab=std::clamp(tab,0,libraryTabCount()-1);
  g_libraryView=(LibraryView)tab;
  g_libraryFilter=0;g_searchQuery.clear();
  rebuildVisibleGames();
  selection=visibleIndexForKey(g_librarySelections[tab]);
  beginScreenFx();
}
static void loadLibraryOrganization(){
  g_favoriteGames.clear();g_collections.clear();g_searchQuery.clear();g_libraryFilter=0;
  int favorites=atoi(storeGet(g_global,"Library/FavoriteCount","0"));
  for(int i=0;i<favorites;i++){std::string key="Library/Favorite"+std::to_string(i);
    const char *value=storeGet(g_global,key.c_str(),"");if(*value)g_favoriteGames.insert(value);}
  int collections=std::max(0,atoi(storeGet(g_global,"Library/CollectionCount","0")));
  for(int i=0;i<collections;i++){Collection collection;std::string prefix="Library/Collection"+std::to_string(i);
    collection.name=storeGet(g_global,(prefix+"Name").c_str(),"");
    int members=std::max(0,atoi(storeGet(g_global,(prefix+"MemberCount").c_str(),"0")));
    for(int j=0;j<members;j++){const char *key=storeGet(g_global,(prefix+"Member"+std::to_string(j)).c_str(),"");if(*key)collection.members.insert(key);}
    if(!collection.name.empty())g_collections.push_back(std::move(collection));}
  const char *start=storeGet(g_global,"Wrapper/StartPage","recent");
  g_libraryView=!strcmp(start,"all")?LibraryView::All:!strcmp(start,"favorites")?LibraryView::Favorites:LibraryView::Recent;
  g_libraryTabOpen={0,0,0};
  g_libraryTabOpen[(int)g_libraryView]=1;
}

static void saveLibraryOrganization(){
  storeRemovePrefix(g_global,"Library/Favorite");storeRemovePrefix(g_global,"Library/Collection");
  std::vector<std::string> favorites(g_favoriteGames.begin(),g_favoriteGames.end());std::sort(favorites.begin(),favorites.end());
  storeSet(g_global,"Library/FavoriteCount",std::to_string(favorites.size()).c_str());
  for(size_t i=0;i<favorites.size();i++)storeSet(g_global,("Library/Favorite"+std::to_string(i)).c_str(),favorites[i].c_str());
  storeSet(g_global,"Library/CollectionCount",std::to_string(g_collections.size()).c_str());
  for(size_t i=0;i<g_collections.size();i++){std::string prefix="Library/Collection"+std::to_string(i);
    storeSet(g_global,(prefix+"Name").c_str(),g_collections[i].name.c_str());
    std::vector<std::string> members(g_collections[i].members.begin(),g_collections[i].members.end());std::sort(members.begin(),members.end());
    storeSet(g_global,(prefix+"MemberCount").c_str(),std::to_string(members.size()).c_str());
    for(size_t j=0;j<members.size();j++)storeSet(g_global,(prefix+"Member"+std::to_string(j)).c_str(),members[j].c_str());}
  storeSave(g_global,LAUNCHER_INI);
}

static void applySort(){
  std::sort(g_games.begin(),g_games.end(),[](const Game &left,const Game &right){return strcasecmp(left.title.c_str(),right.title.c_str())<0;});
  rebuildVisibleGames();
}
// The game played last has the highest number.
static void recordPlayed(const std::string &key){
  long long seq = atoll(storeGet(g_global,"Wrapper/PlaySeq","0")) + 1;
  char b[24]; snprintf(b,sizeof(b),"%lld",seq);
  storeSet(g_global,"Wrapper/PlaySeq",b); storeSave(g_global,LAUNCHER_INI);
  storeSet(g_recent,key.c_str(),b);        storeSave(g_recent,RECENT_INI);
}

// --- what every page is made of -------------------------------------------------
static Uint32 g_fxT = 0;       // screen-entry timestamp for the fade-in
static void beginScreenFx(){ g_fxT=SDL_GetTicks(); g_redrawUntil=g_fxT+220; g_libraryTriggers={}; g_footHits.clear(); }
static void drawFadeIn(){
  if(!g_uiAnimations) return;
  const int D = 160; int el = (int)(SDL_GetTicks() - g_fxT);
  if (el < D) fillRect(0,0,SW,SH,(SDL_Color){0,0,0,(Uint8)(200*(D-el)/D)});
}

// Where a page's content ends. The hints can take two lines on an upright page.
static float pageBottom(){ return SH-ui::FOOTER_HEIGHT-22-(g_launcherPortrait?32:0); }
// Where a page's content goes: below the header, beside the categories in the settings.
static SDL_FRect pagePanel(){
  const float x=ui::Margin()+(g_rail?ui::RailWidth()+ui::RAIL_GAP:0);
  return {x,ui::TOP,SW-ui::Margin()-x,pageBottom()-ui::TOP};
}
static SDL_FRect drawPageFrame(const std::string &title,const std::string &detail={},const std::string &context={}){
  clearUiBackground();
  fillRect(0,0,SW,SH,{6,11,21,110});
  if(!g_rail) ui::PageHeader(title,detail,context);
  else {
    std::vector<ui::Category> categories=g_rail->categories;
    for(ui::Category &category:categories) category.label=uiText(category.label.c_str());
    const std::string &category=categories[g_rail->selected].label;
    // The categories are only icons on an upright page.
    if(g_rail->depth>1) ui::PageHeader(title,category,context);
    else ui::PageHeader(g_launcherPortrait?category:uiText("Settings"),uiText(g_rail->detail.c_str()),context);
    ui::DrawCategories(categories,g_rail->selected,g_rail->focused);
  }
  return pagePanel();
}

// What an event does to the settings' categories: nothing, something, or the page has to close.
enum class RailInput { Page, Handled, Leave };
static RailInput railInput(const SDL_Event &event,TouchKind touch,int x,int y,bool leftChangesValue){
  if(!g_rail) return RailInput::Page;
  Rail &rail=*g_rail;
  const int count=(int)rail.categories.size();
  const auto show=[&](int index){ rail.jump=(index+count)%count; return RailInput::Leave; };
  if(touch==TOUCH_TAP){
    for(int index=0;index<count;index++){
      if(!ui::Contains(ui::CategoryRect(index,count),(float)x,(float)y)) continue;
      uiAudioPlay(UiSound::Navigate);
      rail.focused=false;
      return index==rail.selected&&rail.depth<=1?RailInput::Handled:show(index);
    }
    if(ui::Contains(pagePanel(),(float)x,(float)y)) rail.focused=false;
    return RailInput::Page;
  }
  if(event.type!=SDL_CONTROLLERBUTTONDOWN) return RailInput::Page;
  const int button=event.cbutton.button;
  if(button==SDL_CONTROLLER_BUTTON_LEFTSHOULDER) return show(rail.selected-1);
  if(button==SDL_CONTROLLER_BUTTON_RIGHTSHOULDER) return show(rail.selected+1);
  if(rail.focused){
    if(button==SDL_CONTROLLER_BUTTON_DPAD_UP) return show(rail.selected-1);
    if(button==SDL_CONTROLLER_BUTTON_DPAD_DOWN) return show(rail.selected+1);
    if(button==SDL_CONTROLLER_BUTTON_DPAD_RIGHT||button==BTN_CONFIRM) rail.focused=false;
    else if(button==BTN_X&&rail.info) rail.info(rail.selected);
    else if(button==BTN_CANCEL){ rail.left=true; return RailInput::Leave; }
    return RailInput::Handled;
  }
  if((button==BTN_CANCEL&&rail.depth<=1)||(button==SDL_CONTROLLER_BUTTON_DPAD_LEFT&&!leftChangesValue)){
    rail.focused=true;
    return RailInput::Handled;
  }
  return RailInput::Page;
}

static void drawPageHints(const std::vector<FootItem> &items){
  if(g_rail&&g_rail->focused) drawFooterHints({{"A","Open"},{"X","Info"},{"B","Back"}});
  else drawFooterHints(items);
}

static void drawRows(ui::List &list,int selection,const std::function<ui::Row(int)> &row){
  list.Draw(g_rail&&g_rail->focused?-1:selection,row);
}

// What an event does on a page of rows. Moves the selection by itself.
struct RowInput {
  enum Kind { None, Back, Choose, Step, Button } kind=None;
  int value=0;   // the direction of Step, or the controller button
};
static RowInput rowInput(const SDL_Event &event,const ui::List &list,int count,int &sel,
                         const std::function<ui::Row(int)> &row){
  pumpStick(event);
  int x=0,y=0;
  const TouchKind touch=touchFeed(event,&x,&y);
  const ui::Row current=count?row(sel):ui::Row{};
  const bool stepped=count&&current.kind==ui::Row::Stepped&&current.enabled;
  switch(railInput(event,touch,x,y,stepped)){
    case RailInput::Leave: return {RowInput::Back};
    case RailInput::Handled: return {};
    case RailInput::Page: break;
  }
  if(touch==TOUCH_SCROLL_UP||touch==TOUCH_SCROLL_DOWN){
    const int previous=sel;
    sel=std::clamp(sel+(touch==TOUCH_SCROLL_UP?1:-1)*g_touchScrollSteps,0,std::max(0,count-1));
    if(sel!=previous) uiAudioPlay(UiSound::Navigate);
    return {};
  }
  if(touch==TOUCH_TAP){
    if(y<ui::TOP-8) return {RowInput::Back};
    const int hit=list.Hit((float)x,(float)y);
    if(hit<0||hit>=count) return {};
    sel=hit;
    const ui::Row item=row(hit);
    if(!item.enabled) return {};
    uiAudioPlay(UiSound::Confirm);
    const int arrow=list.HitArrow(item,(float)x);
    return arrow?RowInput{RowInput::Step,arrow}:RowInput{RowInput::Choose};
  }
  if(event.type!=SDL_CONTROLLERBUTTONDOWN) return {};
  const int button=event.cbutton.button;
  switch(button){
    case SDL_CONTROLLER_BUTTON_DPAD_UP:
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
      for(int step=0;step<count;step++){
        sel=(sel+(button==SDL_CONTROLLER_BUTTON_DPAD_UP?count-1:1))%count;
        if(row(sel).enabled) break;
      }
      return {};
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
      return stepped?RowInput{RowInput::Step,button==SDL_CONTROLLER_BUTTON_DPAD_LEFT?-1:1}:RowInput{};
    case BTN_CONFIRM: return count&&current.enabled?RowInput{RowInput::Choose}:RowInput{};
    case BTN_CANCEL: return {RowInput::Back};
    default: return {RowInput::Button,button};
  }
}

// What is being done, on an otherwise empty screen.
static void drawStatus(const std::string &title,const std::string &detail={},double progress=-1,const std::string &extra={}){
  clearUiBackground();
  fillRect(0,0,SW,SH,{6,11,21,110});
  constexpr float inset=40;
  const float width=ui::PopupWidth(840);
  const float height=(detail.empty()?108:150)+(progress>=0?46:0)+(extra.empty()?0:34);
  const float x=(SW-width)/2,y=std::round((SH-height)/2);
  ui::Round({x,y,width,height},22,ui::TILE);
  ui::Line({x+inset,y+34,width-inset*2,40},title,27,ui::INK,0,true,true);
  ui::Line({x+inset,y+84,width-inset*2,32},detail,20,ui::SOFT,0,true);
  float bottom=y+(detail.empty()?98:140);
  if(progress>=0){
    ui::Progress({x+inset,bottom,width-inset*2,12},progress);
    bottom+=30;
  }
  ui::Line({x+inset,bottom-4,width-inset*2,28},extra,18,ui::SOFT,0);
}

static void manageCollections(){
  int sel=0;
  const SettingsPage open;
  const auto row=[&](int index){
    ui::Row item;
    if(index==0){ item.label=tr("Create collection"); item.icon=ui::Icon::Plus; return item; }
    item.label=g_collections[index-1].name;
    item.icon=ui::Icon::Grid;
    item.kind=ui::Row::Opens;
    return item;
  };
  ui::List list;
  const PageScope page([&]{
    list.Layout(drawPageFrame(uiText("Manage collections")),1+(int)g_collections.size(),{{0,""},{1,""}},g_rail!=nullptr);
    drawRows(list,sel,row);
  });
  beginScreenFx();
  for(;;){
    if(!beginUiFrame()||railLeaving()) return;
    SDL_Event event;navRepeat();
    while(pollUiEvent(event)){
      const RowInput input=rowInput(event,list,1+(int)g_collections.size(),sel,row);
      if(input.kind==RowInput::Back) return;
      if(input.kind==RowInput::Choose){
        if(sel){ g_libraryFilter=sel+1;g_searchQuery.clear();rebuildVisibleGames();return; }
        char name[96];
        if(promptText("Create collection","",name,sizeof(name))){
          g_collections.push_back({name,{}});
          sel=(int)g_collections.size();
          saveLibraryOrganization();
        }
      } else if(input.kind==RowInput::Button&&sel){
        Collection &collection=g_collections[sel-1];
        char name[96];
        if(input.value==BTN_X&&promptText("Rename collection",collection.name.c_str(),name,sizeof(name))){
          collection.name=name;
          saveLibraryOrganization();
        } else if(input.value==BTN_Y&&confirmBox("Delete collection?",{collection.name,"",uiText("Games and files are not deleted.")},"Delete")){
          g_collections.erase(g_collections.begin()+sel-1);
          if(g_libraryFilter==sel+1) g_libraryFilter=0;
          else if(g_libraryFilter>sel+1) g_libraryFilter--;
          rebuildVisibleGames();
          sel=std::min(sel,(int)g_collections.size());
          saveLibraryOrganization();
        }
      }
    }
    g_page();
    if(sel) drawPageHints({{"A","Open"},{"X","Rename"},{"Y","Delete"},{"B","Back"}});
    else drawPageHints({{"A","Select"},{"B","Back"}});
    drawFadeIn();presentUi();waitForNextFrame();
  }
}

static void libraryFilterMenu(const SDL_FRect &row){
  std::vector<std::string> labels={uiText("All games"),uiText("Search games"),uiText("Favorites"),uiText("Manage collections")};
  for(const Collection &collection:g_collections)labels.push_back(collection.name);
  std::vector<const char*> choices;for(const std::string &label:labels)choices.push_back(label.c_str());
  const int current = g_libraryFilter==0 ? (g_searchQuery.empty()?0:1) : g_libraryFilter+1+(g_libraryFilter>=2);
  const int selected=dropdown(row,choices.data(),(int)choices.size(),current);
  if(selected<0)return;
  if(selected==0){g_libraryFilter=0;g_searchQuery.clear();}
  else if(selected==1){char query[128];if(promptTextAdvanced("Search games",g_searchQuery.c_str(),query,sizeof(query),false,true)){g_searchQuery=query;g_libraryFilter=0;}}
  else if(selected==2){g_libraryFilter=1;g_searchQuery.clear();}
  else if(selected==3){manageCollections();}
  else {g_libraryFilter=selected-2;g_searchQuery.clear();}
  g_libraryView=LibraryView::All;
  rebuildVisibleGames();
}

// The collections a game is in.
static void editGameCollections(Game &game){
  int sel=0;
  const SettingsPage open;
  const auto row=[&](int index){
    ui::Row item;
    if(index==(int)g_collections.size()){
      item.label=tr("Manage collections"); item.icon=ui::Icon::Edit; item.kind=ui::Row::Opens;
    } else {
      item.label=g_collections[index].name;
      item.icon=ui::Icon::Grid;
      item.kind=ui::Row::Toggle;
      item.on=g_collections[index].members.count(game.key)!=0;
    }
    return item;
  };
  ui::List list;
  const PageScope page([&]{
    const int collections=(int)g_collections.size();
    list.Layout(drawPageFrame(uiText("Collections"),game.title),collections+1,{{0,""},{collections,""}});
    drawRows(list,sel,row);
  });
  beginScreenFx();
  for(;;){
    if(!beginUiFrame()) return;
    SDL_Event event;navRepeat();
    while(pollUiEvent(event)){
      const RowInput input=rowInput(event,list,1+(int)g_collections.size(),sel,row);
      if(input.kind==RowInput::Back) return;
      if(input.kind!=RowInput::Choose) continue;
      if(sel==(int)g_collections.size()){
        manageCollections();
        sel=std::min(sel,(int)g_collections.size());
      } else {
        auto &members=g_collections[sel].members;
        if(!members.erase(game.key)) members.insert(game.key);
      }
      saveLibraryOrganization();rebuildVisibleGames();
    }
    g_page();
    drawPageHints({{"A",sel<(int)g_collections.size()?"Change":"Open"},{"B","Back"}});
    drawFadeIn();presentUi();waitForNextFrame();
  }
}

// A text of a param.sfo file
static std::string sfoString(const std::string &path, const char *want) {
  if(!want||!*want)return {};
  FILE *f = fopen(path.c_str(), "rb");
  if (!f) return {};
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (sz < 20 || sz > (1 << 20)) { fclose(f); return {}; }
  std::vector<uint8_t> d(sz);
  if (fread(d.data(), 1, sz, f) != (size_t)sz) { fclose(f); return {}; }
  fclose(f);

  auto rd32 = [&](size_t o) -> uint32_t {
    return static_cast<uint32_t>(d[o]) |
      (static_cast<uint32_t>(d[o + 1]) << 8) |
      (static_cast<uint32_t>(d[o + 2]) << 16) |
      (static_cast<uint32_t>(d[o + 3]) << 24);
  };
  if (rd32(0) != 0x46535000) return {}; // "\0PSF"
  const uint32_t key_tbl = rd32(0x08);
  const uint32_t data_tbl = rd32(0x0C);
  const uint32_t count = rd32(0x10);
  const size_t fileSize=d.size();
  if(key_tbl>fileSize||data_tbl>fileSize||key_tbl>data_tbl)return {};
  const size_t maximumEntries=(fileSize-0x14)/16;
  if(count>maximumEntries)return {};
  std::string result;
  for (uint32_t i = 0; i < count; i++) {
    const size_t ent=0x14+static_cast<size_t>(i)*16;
    const uint16_t key_off = d[ent] | (d[ent + 1] << 8);
    const uint32_t data_len = rd32(ent + 4);
    const uint32_t data_off = rd32(ent + 12);
    const size_t keyStart=static_cast<size_t>(key_tbl)+key_off;
    if(keyStart<key_tbl||keyStart>=fileSize)continue;
    const void *keyEnd=std::memchr(d.data()+keyStart,'\0',fileSize-keyStart);
    if(!keyEnd)continue;
    const size_t keyLength=static_cast<const uint8_t*>(keyEnd)-(d.data()+keyStart);
    const size_t wantedLength=std::strlen(want);
    if(keyLength==wantedLength&&std::memcmp(d.data()+keyStart,want,wantedLength)==0){
      const size_t start=static_cast<size_t>(data_tbl)+data_off;
      if(start<data_tbl||start>fileSize||data_len>fileSize-start)continue;
      const char *value=reinterpret_cast<const char *>(d.data()+start);
      result.assign(value,strnlen(value,data_len));
      break;
    }
  }
  return result;
}
// A worker thread finds the games, which are shown as they come.
struct LibraryScanState {
  std::atomic<bool> cancel{false};
  std::atomic<bool> complete{true};
  std::mutex mutex;
  std::deque<Game> ready;
  std::thread worker;
  bool cacheDirty=false;
  bool finalized=true;
  size_t unsortedPublished=0;
};
static LibraryScanState g_libraryScan;

static std::string metadataCacheKey(const std::string &tid,const char *field){
  return "LibraryCache/"+tid+"/"+field;
}

static void stopGameScan(){
  g_libraryScan.cancel=true;
  if(g_libraryScan.worker.joinable())g_libraryScan.worker.join();
  std::lock_guard<std::mutex> lock(g_libraryScan.mutex);
  g_libraryScan.ready.clear();g_libraryScan.complete=true;
}

// 1 American, 2 European, 3 Japanese, as the flags. 0: Asian, or not from a card or the store.
static int regionOf(const std::string &titleId){
  if(titleId.size()<4||titleId.compare(0,3,"PCS")) return 0;
  switch(titleId[3]){
    case 'A': case 'E': return 1;
    case 'B': case 'F': return 2;
    case 'C': case 'G': return 3;
  }
  return 0;
}

// The names of a folder's files that are larger than least bytes, in lower case.
static std::unordered_set<std::string> listFileNames(const char *folder,uint64_t least){
  std::vector<FolderEntry> entries;
  ListFolder(folder,entries);
  std::unordered_set<std::string> names;
  for(const FolderEntry &entry:entries) if(entry.file&&entry.size>least) names.insert(foldedKey(entry.name));
  return names;
}

static void scanGames(const Store &metadata,const Store &titles,const Store &recent){
  const auto profiles=listFileNames(GAMECFG_DIR,STORE_HEADER.size()),covers=listFileNames(COVERS_DIR,0);
  std::vector<FolderEntry> entries;
  ListFolder(APP_DIR,entries,&g_libraryScan.cancel);
  for(const FolderEntry &entry:entries){
    if(g_libraryScan.cancel) break;
    if(!entry.folder||entry.name[0]=='.') continue;
    Game game;
    game.key=game.title_id=entry.name;
    game.path=std::string(APP_DIR)+"/"+game.title_id;
    const std::string sfo=game.path+"/sce_sys/param.sfo";
    struct stat info{};
    if(stat(sfo.c_str(),&info)!=0||!S_ISREG(info.st_mode)) continue;
    game.iconPath=game.path+"/sce_sys/icon0.png";
    game.region=regionOf(game.title_id);
    game.metadataSize=(long long)info.st_size;
    game.metadataModified=(long long)info.st_mtime;
    if(atoll(storeGet(metadata,metadataCacheKey(game.title_id,"Size").c_str(),"-1"))==game.metadataSize&&
       atoll(storeGet(metadata,metadataCacheKey(game.title_id,"Modified").c_str(),"-1"))==game.metadataModified)
      game.metadataTitle=storeGet(metadata,metadataCacheKey(game.title_id,"Title").c_str(),"");
    if(game.metadataTitle.empty()){
      game.metadataTitle=sfoString(sfo,"TITLE");
      if(game.metadataTitle.empty()) game.metadataTitle=sfoString(sfo,"STITLE");
      std::replace(game.metadataTitle.begin(),game.metadataTitle.end(),'\n',' ');
      game.metadataChanged=true;
    }
    game.title=storeGet(titles,game.key.c_str(),game.metadataTitle.empty()?game.title_id.c_str():game.metadataTitle.c_str());
    game.played=atoll(storeGet(recent,game.key.c_str(),"0"));
    game.hasCfg=profiles.count(foldedKey(game.key+".ini"))!=0;
    game.hasCover=covers.count(foldedKey(game.key+".png"))!=0;
    std::lock_guard<std::mutex> lock(g_libraryScan.mutex);
    g_libraryScan.ready.push_back(std::move(game));
    if(g_libraryScan.ready.size()==1||g_libraryScan.ready.size()%8==0) wakeUi();
  }
  g_libraryScan.complete=true;
  wakeUi();
}

static void startGameScan(){
  stopGameScan();
  cancelQueuedCoverDecodes();
  for(Game &game:g_games) releaseGameArtwork(game);
  g_games.clear();g_visibleGames.clear();g_coverUseSerial=0;
  g_libraryScan.cancel=g_libraryScan.complete=false;
  g_libraryScan.cacheDirty=g_libraryScan.finalized=false;
  g_libraryScan.unsortedPublished=0;
  g_libraryScan.worker=std::thread([metadata=g_global,titles=g_titles,recent=g_recent]{ scanGames(metadata,titles,recent); });
}

static void pumpGameScan(){
  const bool complete=g_libraryScan.complete;   // (before the queue is looked at)
  // At most 4 ms per frame, so that input and drawing stay smooth.
  const Uint32 start=SDL_GetTicks();
  size_t published=0;
  bool drained=false;
  while(SDL_GetTicks()-start<4){
    Game game;
    {
      std::lock_guard<std::mutex> lock(g_libraryScan.mutex);
      drained=g_libraryScan.ready.empty();
      if(drained) break;
      game=std::move(g_libraryScan.ready.front());
      g_libraryScan.ready.pop_front();
    }
    if(game.metadataChanged){
      storeSet(g_global,metadataCacheKey(game.title_id,"Size").c_str(),std::to_string(game.metadataSize).c_str());
      storeSet(g_global,metadataCacheKey(game.title_id,"Modified").c_str(),std::to_string(game.metadataModified).c_str());
      storeSet(g_global,metadataCacheKey(game.title_id,"Title").c_str(),game.metadataTitle.c_str());
      g_libraryScan.cacheDirty=true;
    }
    g_games.push_back(std::move(game));
    published++;
  }
  g_libraryScan.unsortedPublished+=published;
  if(complete&&drained){
    if(g_libraryScan.worker.joinable()) g_libraryScan.worker.join();
    if(g_libraryScan.cacheDirty) storeSave(g_global,LAUNCHER_INI);
    applySort();
    g_libraryScan.finalized=true;
  }else if(published&&(g_games.size()<=24||g_libraryScan.unsortedPublished>=16)){
    applySort();
    g_libraryScan.unsortedPublished=0;
  }else if(published) rebuildVisibleGames();
}

static std::string coverPath(const Game &g) { return std::string(COVERS_DIR) + "/" + g.key + ".png"; }

static std::string backgroundPath(const Game &game){
  return std::string(COVERS_DIR)+"/"+game.key+".background.png";
}
static std::string artworkKey(const Game &game,const char *field){
  return "Artwork/"+game.key+"/"+field;
}
static int g_cover_budget = 1 << 30;
static constexpr int COVER_REQUEST_BUDGET = 48;
static constexpr int COVER_UPLOAD_BUDGET = 2;
static constexpr size_t COVER_JOB_LIMIT = 96;
static constexpr size_t COVER_READY_LIMIT = 4;

// A texture of a surface, which is freed.
static SDL_Texture *takeTexture(SDL_Surface *surface) {
  SDL_Texture *texture=surface?SDL_CreateTextureFromSurface(g_ren,surface):nullptr;
  SDL_FreeSurface(surface);
  if(texture) SDL_SetTextureBlendMode(texture,SDL_BLENDMODE_BLEND);
  return texture;
}

// A picture to be shown within a box of layout units, at the output's resolution.
static SDL_Texture *loadFittedTexture(const std::string &path,int width,int height) {
  SDL_Surface *source=ui::LoadPicture(path);
  if(!source) return nullptr;
  const SDL_Rect size=ui::Fitted(source->w,source->h,{0,0,(int)std::lround(width*g_uiScale),(int)std::lround(height*g_uiScale)});
  SDL_Surface *scaled=ui::Scaled(source,size.w,size.h);
  SDL_FreeSurface(source);
  return takeTexture(scaled);
}
static Game *findGameByKey(const std::string &key){
  const auto found=std::find_if(g_games.begin(),g_games.end(),[&](const Game &game){return game.key==key;});
  return found==g_games.end()?nullptr:&*found;
}

struct CoverDecodeJob {
  std::string key;
  bool background=false;
  std::vector<std::string> paths;
  int width=0,height=0;   // at most
  Uint64 request=0;
  Uint64 epoch=0;
};
struct CoverDecodeResult {
  std::string key;
  bool background=false;
  Uint64 request=0;
  std::unique_ptr<SDL_Surface,decltype(&SDL_FreeSurface)> picture{nullptr,SDL_FreeSurface};
};
static std::mutex g_coverDecodeMutex;
static std::condition_variable g_coverDecodeCondition;
static std::deque<CoverDecodeJob> g_coverDecodeJobs;
static std::deque<CoverDecodeResult> g_coverDecodeReady;
static std::thread g_coverDecodeWorker;
static bool g_coverDecodeStarted=false,g_coverDecodeStop=false;
static Uint64 g_coverDecodeEpoch=1,g_coverRequestSerial=0;

static std::vector<std::string> coverCandidatePaths(const Game &game){
  std::vector<std::string> paths{coverPath(game)};
  if(!game.iconPath.empty()&&game.iconPath!=paths.front())paths.emplace_back(game.iconPath);
  return paths;
}

static CoverDecodeResult decodeCover(const CoverDecodeJob &job) {
  CoverDecodeResult result;result.key=job.key;result.background=job.background;result.request=job.request;
  for(const std::string &path:job.paths){
    SDL_Surface *source=ui::LoadPicture(path);
    if(!source) continue;
    if(source->w<=8192&&source->h<=8192&&source->w*source->h<=16*1024*1024){
      SDL_Rect size{0,0,source->w,source->h};
      if(size.w>job.width||size.h>job.height) size=ui::Fitted(size.w,size.h,{0,0,job.width,job.height});
      result.picture.reset(ui::Scaled(source,size.w,size.h));
    }
    SDL_FreeSurface(source);
    if(result.picture) break;
  }
  return result;
}

static void coverDecodeThread(){
  for(;;){
    CoverDecodeJob job;
    {
      std::unique_lock<std::mutex> lock(g_coverDecodeMutex);
      g_coverDecodeCondition.wait(lock,[]{return g_coverDecodeStop||
          (!g_coverDecodeJobs.empty()&&g_coverDecodeReady.size()<COVER_READY_LIMIT);});
      if(g_coverDecodeStop)return;
      job=std::move(g_coverDecodeJobs.front());g_coverDecodeJobs.pop_front();
    }
    CoverDecodeResult result=decodeCover(job);bool publish=false;
    {
      std::lock_guard<std::mutex> lock(g_coverDecodeMutex);
      if(!g_coverDecodeStop&&job.epoch==g_coverDecodeEpoch){
        g_coverDecodeReady.emplace_back(std::move(result));publish=true;
      }
    }
    if(publish) wakeUi();
  }
}

static void startCoverDecodeWorker(){
  std::lock_guard<std::mutex> lock(g_coverDecodeMutex);
  if(g_coverDecodeStarted)return;
  g_coverDecodeStop=false;g_coverDecodeStarted=true;
  g_coverDecodeWorker=std::thread(coverDecodeThread);
}

static void stopCoverDecodeWorker(){
  {
    std::lock_guard<std::mutex> lock(g_coverDecodeMutex);
    if(!g_coverDecodeStarted)return;
    g_coverDecodeStop=true;g_coverDecodeJobs.clear();g_coverDecodeReady.clear();
  }
  g_coverDecodeCondition.notify_all();
  if(g_coverDecodeWorker.joinable())g_coverDecodeWorker.join();
  std::lock_guard<std::mutex> lock(g_coverDecodeMutex);g_coverDecodeStarted=false;
}

static void cancelQueuedCoverDecodes() {
  {
    std::lock_guard<std::mutex> lock(g_coverDecodeMutex);
    ++g_coverDecodeEpoch;g_coverDecodeJobs.clear();g_coverDecodeReady.clear();
  }
  for(Game &game:g_games){game.coverQueued=game.backgroundQueued=false;game.coverRequest=game.backgroundRequest=0;}
  g_coverDecodeCondition.notify_all();
}

static void queueCoverDecode(Game &game,bool priority,bool background=false) {
  bool &queued=background?game.backgroundQueued:game.coverQueued;
  bool &tried=background?game.triedBackground:game.triedCover;
  Uint64 &request=background?game.backgroundRequest:game.coverRequest;
  if((background?game.background:game.cover)||tried) return;
  if(queued){
    if(priority){
      std::lock_guard<std::mutex> lock(g_coverDecodeMutex);
      const auto found=std::find_if(g_coverDecodeJobs.begin(),g_coverDecodeJobs.end(),
          [&](const CoverDecodeJob &job){return job.request==request;});
      if(found!=g_coverDecodeJobs.end()&&found!=g_coverDecodeJobs.begin()){
        CoverDecodeJob job=std::move(*found);g_coverDecodeJobs.erase(found);
        g_coverDecodeJobs.emplace_front(std::move(job));g_coverDecodeCondition.notify_one();
      }
    }
    return;
  }
  if(g_cover_budget<=0)return;
  --g_cover_budget;
  CoverDecodeJob job;job.key=game.key;job.background=background;
  job.paths=background?std::vector<std::string>{backgroundPath(game)}:coverCandidatePaths(game);
  // As sharp as the output needs: backgrounds up to 1080p.
  const float detail=background?std::clamp(g_uiScale,1.f,1.5f):1.f;
  job.width=(int)((background?1280:360)*detail);job.height=(int)((background?720:540)*detail);
  job.request=++g_coverRequestSerial;request=job.request;queued=true;
  CoverDecodeJob dropped;bool didDrop=false;
  {
    std::lock_guard<std::mutex> lock(g_coverDecodeMutex);job.epoch=g_coverDecodeEpoch;
    if(g_coverDecodeJobs.size()>=COVER_JOB_LIMIT){
      dropped=std::move(g_coverDecodeJobs.back());g_coverDecodeJobs.pop_back();didDrop=true;
    }
    if(priority)g_coverDecodeJobs.emplace_front(std::move(job));
    else g_coverDecodeJobs.emplace_back(std::move(job));
  }
  if(didDrop) if(Game *old=findGameByKey(dropped.key)){
    Uint64 &oldRequest=dropped.background?old->backgroundRequest:old->coverRequest;
    if(oldRequest==dropped.request){
      (dropped.background?old->backgroundQueued:old->coverQueued)=false;
      oldRequest=0;
    }
  }
  g_coverDecodeCondition.notify_one();
}

static void touchCover(Game &g) {
  if (g.cover) g.coverUse = ++g_coverUseSerial;
}

static void evictLeastRecentlyUsedCover() {
  Game *victim = nullptr;
  for (auto &candidate : g_games)
    if (candidate.cover && (!victim || candidate.coverUse < victim->coverUse)) victim = &candidate;
  if (!victim) return;
  SDL_DestroyTexture(victim->cover);
  victim->cover = nullptr;
  victim->coverUse = 0;
  victim->triedCover = false;
}

static void installCover(Game &g, SDL_Texture *cover) {
  if (!cover) return;
  size_t resident = 0;
  for (const auto &candidate : g_games) if (candidate.cover) resident++;
  if (resident >= COVER_CACHE_LIMIT) evictLeastRecentlyUsedCover();
  g.cover = cover;
  g.coverAt = SDL_GetTicks();
  touchCover(g);
}

static void installBackground(Game &game,SDL_Texture *texture){
  size_t resident=0;
  Game *victim=nullptr;
  for(Game &candidate:g_games){
    if(!candidate.background) continue;
    ++resident;
    if(candidate.key==g_backgroundCurrent||candidate.key==g_backgroundPrevious||candidate.key==g_backgroundTarget) continue;
    if(!victim||candidate.backgroundUse<victim->backgroundUse) victim=&candidate;
  }
  if(resident>=BACKGROUND_CACHE_LIMIT){
    if(!victim){ SDL_DestroyTexture(texture); game.triedBackground=false; return; }
    SDL_DestroyTexture(victim->background);victim->background=nullptr;
    victim->backgroundUse=0;victim->triedBackground=false;
  }
  game.background=texture;game.backgroundUse=++g_coverUseSerial;
}

static void pumpCoverDecodeResults() {
  int uploads=0,processed=0;
  while(processed<12){
    CoverDecodeResult result;
    {
      std::lock_guard<std::mutex> lock(g_coverDecodeMutex);
      if(g_coverDecodeReady.empty())break;
      if(g_coverDecodeReady.front().picture&&uploads>=COVER_UPLOAD_BUDGET)break;
      result=std::move(g_coverDecodeReady.front());g_coverDecodeReady.pop_front();
    }
    g_coverDecodeCondition.notify_one();++processed;
    Game *game=findGameByKey(result.key);
    if(!game||
       (result.background?game->backgroundRequest:game->coverRequest)!=result.request)continue;
    (result.background?game->backgroundQueued:game->coverQueued)=false;
    (result.background?game->triedBackground:game->triedCover)=true;
    if(result.picture){
      SDL_Texture *texture=SDL_CreateTextureFromSurface(g_ren,result.picture.get());++uploads;
      if(texture){
        SDL_SetTextureBlendMode(texture,SDL_BLENDMODE_BLEND);
        if(result.background) installBackground(*game,texture);
        else installCover(*game,texture);
      }
    }
  }
}

// For another output size.
static void reloadArtwork(){
  cancelQueuedCoverDecodes();
  for(Game &game:g_games){
    releaseGameArtwork(game);
    game.triedCover=game.triedBackground=false;
  }
}

static void ensureCover(Game &g,bool priority=false) {
  if (g.cover) { touchCover(g); return; }
  queueCoverDecode(g,priority);
}
static void reloadCover(Game &g) {
  if (g.cover) { SDL_DestroyTexture(g.cover); g.cover = nullptr; }
  g.coverUse=0;g.triedCover=false;g.coverQueued=false;g.coverRequest=0;
  g.hasCover=regularFileExists(coverPath(g));
  g_cover_budget=std::max(g_cover_budget,1);queueCoverDecode(g,true);
}

static void reloadBackground(Game &game){
  if(game.background) SDL_DestroyTexture(game.background);
  game.background=nullptr;game.backgroundUse=0;game.triedBackground=false;
  game.backgroundQueued=false;game.backgroundRequest=0;
}

static void drawBackgroundArtwork(const std::string &key,Uint8 alpha){
  Game *game=findGameByKey(key);
  if(!game||!alpha) return;
  SDL_Texture *texture=game->background?game->background:game->triedBackground?game->cover:nullptr;
  if(!texture) return;
  if(game->background) game->backgroundUse=++g_coverUseSerial;
  else touchCover(*game);
  int width=0,height=0;SDL_QueryTexture(texture,nullptr,nullptr,&width,&height);
  if(width<1||height<1) return;
  SDL_Rect src{0,0,width,height},destination{0,0,SW,SH};
  if((long long)width*SH>(long long)height*SW){src.w=height*SW/SH;src.x=(width-src.w)/2;}
  else {src.h=width*SH/SW;src.y=(height-src.h)/2;}
  SDL_SetTextureColorMod(texture,205,205,205);SDL_SetTextureAlphaMod(texture,alpha);
  SDL_RenderCopy(g_ren,texture,&src,&destination);
  SDL_SetTextureColorMod(texture,255,255,255);SDL_SetTextureAlphaMod(texture,255);
}

static void drawClassicBackground(){
  Game *target=findGameByKey(g_backgroundTarget);
  bool ready=!target;
  if(target){
    if(target->background) target->backgroundUse=++g_coverUseSerial;
    else queueCoverDecode(*target,true,true);
    if(target->triedBackground&&!target->background) ensureCover(*target,true);
    ready=target->background||(target->triedBackground&&(target->cover||target->triedCover));
  }
  if(ready&&g_backgroundCurrent!=g_backgroundTarget){
    g_backgroundPrevious=g_backgroundCurrent;g_backgroundCurrent=g_backgroundTarget;
    g_backgroundSince=SDL_GetTicks();
  }
  const Uint32 elapsed=SDL_GetTicks()-g_backgroundSince;
  const Uint8 alpha=!g_uiAnimations||elapsed>=300?255:(Uint8)(elapsed*255/300);
  if(alpha==255) g_backgroundPrevious.clear();
  else g_redrawUntil=SDL_GetTicks()+100;
  drawBackgroundArtwork(g_backgroundPrevious,255);
  drawBackgroundArtwork(g_backgroundCurrent,alpha);
  fillRect(0,0,SW,SH,{0,0,0,25});
  drawGradient({0,0,SW*2/3,SH},{0,0,0,120},{0,0,0,0},true);
  drawGradient({0,SH/2,SW,SH-SH/2},{0,0,0,0},{0,0,0,220});
}

// The console's keyboard. False when it was cancelled.
static bool promptTextAdvanced(const char *header, const char *initial, char *out,
                               size_t outSize, bool password, bool allowEmpty, const char *subText, const char *guideText) {
  SwkbdConfig kbd;
  out[0] = 0;
  if (R_FAILED(swkbdCreate(&kbd, 0))) return false;
  if(password) swkbdConfigMakePresetPassword(&kbd);
  else swkbdConfigMakePresetDefault(&kbd);
  if (header) swkbdConfigSetHeaderText(&kbd, tr(header));
  if (subText) swkbdConfigSetSubText(&kbd, tr(subText));
  if (guideText) swkbdConfigSetGuideText(&kbd, tr(guideText));
  if (initial && *initial) swkbdConfigSetInitialText(&kbd, initial);
  swkbdConfigSetStringLenMax(&kbd, (u32)(outSize - 1));
  // (a character takes up to three bytes, and swkbdShow ends the text behind a buffer it doesn't fit in)
  std::vector<char> text(outSize * 3);
  Result rc = swkbdShow(&kbd, text.data(), text.size());
  swkbdClose(&kbd);
  size_t length = R_SUCCEEDED(rc) ? strlen(text.data()) : 0;
  if (length >= outSize)
    for (length = outSize - 1; length && ((unsigned char)text[length] & 0xC0) == 0x80;) length--;
  memcpy(out, text.data(), length);
  out[length] = 0;
  return R_SUCCEEDED(rc) && (allowEmpty || out[0]);
}
static bool promptText(const char *header, const char *initial, char *out, size_t outSize) {
  return promptTextAdvanced(header,initial,out,outSize,false,false);
}

// The settings of a game don't have this one: it is for all of them.
static bool isGlobalOption([[maybe_unused]] const Opt &option) {
#ifdef __SWITCH2__
  return option.key&&!strcmp(option.key,GAMESHARE_PLAYER_KEY);
#else
  return false;
#endif
}

static int choiceIdx(const Opt &o) {
  const char *cur = iniGet(o.key, o.def);
  for (int i=0;i<o.nch;i++) if (!strcmp(o.ch[i].val, cur)) return i;
  return -1;
}
static bool isSwitchOption(const Opt &option) {
  if(option.type!=OT_CHOICE || option.nch!=2 || choiceIdx(option)<0) return false;
  const std::string_view first = option.ch[0].label;
  const std::string_view second = option.ch[1].label;
  return (first=="Off" && second=="On") || (first=="On" && second=="Off");
}

static bool isVulkanOnlyOption(const Opt &o) {
  if (!o.key) return false;
  return !strcmp(o.key,"memory-mapping") || !strcmp(o.key,"high-accuracy") ||
         !strcmp(o.key,"force-full-precision") ||
         !strcmp(o.key,"async-pipeline-compilation") || !strcmp(o.key,"fsr-sharpness") ||
         !strncmp(o.key,"switch-lsfg-",12) || !strncmp(o.key,"switch-mako-",12);
}
// Deko3D has the options and screen filters of Vulkan
static bool hasVulkanOptions() {
  const char *backend=iniGet("backend-renderer",DEFAULT_BACKEND);
  return !strcmp(backend,"Vulkan") || !strcmp(backend,"Deko3D");
}
static bool isUnavailableVulkanOption(const Opt &o) {
  return isVulkanOnlyOption(o) && !hasVulkanOptions();
}
static std::string shortcutLabel(const std::string &value) {
  const uint32_t buttons=touch_mapping::parse_shortcut(value);
  return buttons?touch_mapping::shortcut_label(buttons,LauncherLocalization::Translate):tr("Off");
}
// Whether an option has an effect with the others as they are
static bool optEnabled(const Opt &o) {
  if(o.key && !strcmp(o.key,"switch-touch-bindings") &&
     strcmp(iniGet("switch-touch-mode","rear"),"custom")) return false;
  if(o.key && !strcmp(o.key,"switch-rear-touch") &&
     !strcmp(iniGet("switch-touch-mode","rear"),"rear") &&
     strcmp(iniGet("pstv-mode","false"),"true")) return false;
  if(o.key && !strcmp(o.key,"fsr-sharpness") &&
     strcmp(iniGet("screen-filter","Bilinear"),"FSR")) return false;
  if(o.key && !strcmp(o.key,"spirv-shader") &&
     strcmp(iniGet("backend-renderer",DEFAULT_BACKEND),"Zink") &&
     strcmp(iniGet("backend-renderer",DEFAULT_BACKEND),"OpenGL")) return false;
  // Vulkan picks how it presents by itself
  if(o.key && !strcmp(o.key,"v-sync") &&
     !strcmp(iniGet("backend-renderer",DEFAULT_BACKEND),"Vulkan")) return false;
  if(o.type!=OT_STATUS && isUnavailableVulkanOption(o)) return false;
  if(o.type!=OT_STATUS && o.key && !strncmp(o.key,"switch-lsfg-",12) &&
     !lsfgDllInstalled()) return false;
  if(o.key && !strncmp(o.key,"switch-lsfg-",12) && strcmp(o.key,"switch-lsfg-enabled") &&
     strcmp(iniGet("switch-lsfg-enabled","false"),"true")) return false;
  if(o.key && !strcmp(o.key,"switch-mako-sharpness") &&
     strcmp(iniGet("switch-mako-scaler","false"),"true")) return false;
  return !o.gateKey || strcmp(iniGet(o.gateKey, ""), o.gateOff) != 0;
}
static void optValue(const Opt &o, char *out, int n) {
  out[0]=0;
  if(o.key && !strcmp(o.key,"spirv-shader") &&
     strcmp(iniGet("backend-renderer",DEFAULT_BACKEND),"Zink") &&
     strcmp(iniGet("backend-renderer",DEFAULT_BACKEND),"OpenGL")) {
    snprintf(out,n,"%s",LauncherLocalization::Translate("OpenGL / Zink only").data()); return;
  }
  if(isUnavailableVulkanOption(o)) {
    snprintf(out,n,"%s",LauncherLocalization::Translate("Vulkan / " DEKO3D_NAME " only").data()); return;
  }
  if(o.key && !strcmp(o.key,"screen-filter") && !hasVulkanOptions()) {
    const char *filter=iniGet(o.key,o.def);
    if(strcmp(filter,"FXAA")) filter="Bilinear";
    snprintf(out,n,"%s",LauncherLocalization::Translate(filter).data()); return;
  }
  if (o.type==OT_CHOICE){ int i=choiceIdx(o); const char *raw=i>=0?optChoices(o)[i].label:iniGet(o.key,o.def);
    const std::string_view shown=i>=0?LauncherLocalization::Translate(raw):std::string_view(raw);
    snprintf(out,n,"%s",shown.data()); }
  else if (o.type==OT_RANGE){
    if(o.key && !strcmp(o.key,"switch-mako-sharpness")) snprintf(out,n,"%s%%", iniGet(o.key,o.def));
    else snprintf(out,n,"%s", iniGet(o.key,o.def));
  }
  else if (o.type==OT_TEXT){
    const char *v=iniGet(o.key,o.def);
    if(!strcmp(o.key,"switch-touch-bindings")){
      const auto bindings=touch_mapping::parse_bindings(v,shouldersSwapped());
      const int count=(int)std::count_if(bindings.begin(),bindings.end(),[](const auto &b){return b.button!=touch_mapping::Button::None;});
      snprintf(out,n,"%d / %zu",count,bindings.size());
    } else snprintf(out,n,"%s",LauncherLocalization::Translate(*v?"Configured":"Not configured").data());   // (the SteamGridDB key)
  }
  else if (o.type==OT_MULTI){
    const int count=(int)splitCsv(iniGet(o.key,o.def?o.def:"")).size();
    if(count==0) snprintf(out,n,"%s",LauncherLocalization::Translate("None").data());
    else snprintf(out,n,"%d",count);
  }
  else if (o.type==OT_SHORTCUT) snprintf(out,n,"%s",shortcutLabel(iniGet(o.key,o.def)).c_str());
  else if (o.type==OT_SUBMENU) snprintf(out,n,">");
  else if (o.type==OT_STATUS) {
#ifdef __SWITCH2__
    if(o.key && !strcmp(o.key,"cpu-cores")) snprintf(out,n,"%d / 6",allowedCpuCores());
#else
    if(o.key && !strcmp(o.key,"cpu-cores")) snprintf(out,n,"%d / 4",allowedCpuCores());
#endif
    else {const std::string_view shown=LauncherLocalization::Translate(lsfgDllInstalled()?"Installed":"Missing");snprintf(out,n,"%s",shown.data());}
  }
}

// The colour of a measured value: green when it is as it should be, else red. False for the other rows.
static bool optValueVerdictColor(const Opt &o, SDL_Color *out) {
  if(o.type!=OT_STATUS || !o.key) return false;
#ifdef __SWITCH2__
  constexpr int cores=6;
#else
  constexpr int cores=4;
#endif
  const bool good=!strcmp(o.key,"cpu-cores")?allowedCpuCores()>=cores:lsfgDllInstalled();
  *out = good ? ui::GOOD : ui::WARNING;
  return true;
}
static void optAdjust(const Opt &o, int dir) {
  if (!optEnabled(o)) return;
  if(o.type==OT_CHOICE && o.key && !strcmp(o.key,"screen-filter") && !hasVulkanOptions()) {
    const bool fxaa=!strcmp(iniGet(o.key,o.def),"FXAA");
    iniSet(o.key,fxaa?"Bilinear":"FXAA"); return;
  }
  if (o.type==OT_CHOICE){ int i=choiceIdx(o); if(i<0)i=0; i=(i+dir+o.nch)%o.nch; iniSet(o.key,o.ch[i].val); }
  else if (o.type==OT_RANGE){ int v=atoi(iniGet(o.key,o.def))+dir*o.step; if(v<o.lo)v=o.lo; if(v>o.hi)v=o.hi; char b[24]; snprintf(b,sizeof(b),"%d",v); iniSet(o.key,b); }
}

static bool canResetOption(const Opt &option){
  return option.key&&option.def&&
    (option.type==OT_CHOICE||option.type==OT_RANGE||option.type==OT_TEXT||option.type==OT_MULTI||option.type==OT_SHORTCUT);
}
static bool resetOption(const Opt &option) {
  if(!canResetOption(option))return false;
  if(g_active==&g_game) storeRemove(g_game,option.key);
  else storeSet(*g_active,option.key,option.def);
  return true;
}

static ui::Row optionRow(const Opt &option){
  ui::Row row;
  row.label=tr(option.label);
  row.enabled=optEnabled(option);
  if(option.type==OT_SUBMENU){ row.kind=ui::Row::Opens; return row; }
  if(isSwitchOption(option)){
    row.kind=ui::Row::Toggle;
    row.on=!strcmp(option.ch[choiceIdx(option)].label,"On");
    return row;
  }
  char value[256]; optValue(option,value,sizeof(value));
  row.value=value;
  if(option.type==OT_TEXT||option.type==OT_MULTI||option.type==OT_SHORTCUT) row.kind=ui::Row::Opens;
  else if(option.type!=OT_STATUS) row.kind=ui::Row::Stepped;
  optValueVerdictColor(option,&row.valueColor);
  return row;
}

static std::vector<FootItem> optionHints(const Opt &option){
  std::vector<FootItem> hints;
  if(optEnabled(option)&&option.type!=OT_STATUS)
    hints.push_back({"A",option.type==OT_SUBMENU?"Open":option.type==OT_TEXT||option.type==OT_MULTI||option.type==OT_SHORTCUT?"Edit":
                         isSwitchOption(option)?"Change":"Select"});
  hints.push_back({"X","Info"});
  if(canResetOption(option)) hints.push_back({"Y","Reset"});
  hints.push_back({"B","Back"});
  return hints;
}

struct SettingHelpEntry { const char *key; const char *kind; const char *text; };
static const SettingHelpEntry SETTING_HELP[] = {
#ifdef __SWITCH2__
  {GAMESHARE_PLAYER_KEY, "GameShare", "Press Minus on a game to play it with another Nintendo Switch or Switch 2 console. Shared lets both consoles drive the Vita; the other console's touch screen also reaches the front touch, and its gyro the motion. Guest only gives the controls to the other console alone, this console keeping the quick menu. The quick menu of either console can change it during play."},
#endif
  {"modules-mode","Compatibility","Controls whether Vita system modules are loaded automatically or from a manual list. Automatic is recommended for most games."},
  {"lle-modules","Compatibility","Chooses which decrypted firmware modules are loaded natively instead of being emulated. It needs Modules mode set to something other than Automatic, and installed firmware. Picking nothing in Manual mode loads no modules at all, which is usually worse than Automatic."},
  {"cpu-opt","Performance","Enables Vita3K CPU optimisations. Disable only when diagnosing a title-specific CPU emulation problem."},
#ifdef __SWITCH2__
  {"switch-hardware-video","Performance","Decodes videos with the console's video decoder and leaves the CPU to the game. It works for games that use the Vita's own video player. Turn it off if a video stops or shows wrong pictures."},
#else
  {"switch-hardware-video","Performance","Decodes the videos of games with the console's video decoder and leaves the CPU to the game. Turn it off if a video stops or shows wrong pictures."},
#endif
  {"accurate-thread-scheduling","Compatibility","Runs the game's threads the way a PS Vita schedules them: threads left at the default CPU affinity take turns by priority instead of all running at once. Fixes games that freeze or misbehave from threads running out of order; slower, so leave it off unless a game needs it."},
#ifdef __SWITCH2__
  {"cpu-cores","Performance","How many of the console's six CPU cores this session may use. Six is correct: the emulator keeps vblank, audio and rendering on the last core, so the other five stay free for the emulated Vita and its shader compilers."},
#else
  {"cpu-cores","Performance","How many of the console's four CPU cores this session may use. Four is correct: the emulator keeps vblank, audio and rendering on the fourth core so all three others stay free for the emulated Vita. Three means the launcher was started without a shortcut, and that work has to share the game's cores. Create a shortcut from the installer to get the fourth."},
#endif
  {"file-loading-delay","Compatibility","Adds a delay to file reads for games that depend on storage timing. 0 ms disables it."},
  {"switch-lsfg-enabled","Frame generation","Prepares LSFG frame generation (2x-4x Fixed or Adaptive) for this game. Open the in-game quick menu with L + R + Plus to turn it on or off or adjust mode and post-processing live. It does not increase emulation speed."},
  {"lsfg-dll","Frame generation","Shows whether Lossless.dll (from your own copy of Lossless Scaling) is installed in sdmc:/config/lsfg/Lossless.dll (or sdmc:/switch/vita3k/lsfg/Lossless.dll). MAKO Scaler and MAKO SMAA do not require Lossless.dll."},
  {"switch-lsfg-model","Frame generation model","Chooses which of Lossless Scaling's models makes the extra frames. LSFG 4 needs the Lossless.dll of Lossless Scaling 3.3 or later; with an older one, LSFG 3.1 runs."},
  {"switch-lsfg-mode","Frame generation","Adaptive adjusts the number of generated frames dynamically (up to 4x) to hit the target refresh rate and handles 25/30/50/60 FPS cadences automatically. Fixed inserts a constant multiplier (2x, 3x, or 4x) per game frame."},
  {"switch-lsfg-multiplier","Frame generation","Sets the constant frame multiplication factor (2x, 3x, or 4x) when Mode is set to Fixed."},
  {"switch-lsfg-target-fps","Frame generation","Sets the target output frame rate when Mode is set to Adaptive. Auto matches the active display refresh rate."},
  {"switch-lsfg-flow-scale","Frame generation quality","Sets the optical-flow resolution. Quarter uses the least GPU time and memory and suits the Switch; Half keeps more motion detail and is the Switch 2 default; Full keeps the most and costs the most."},
  {"switch-lsfg-performance","Frame generation performance","Uses LSFG's lighter performance-oriented path. Disable it only when image quality matters more than GPU headroom."},
#ifdef __SWITCH2__
  {"switch-lsfg-fp16","Frame generation performance","Uses half-precision (FP16) optical-flow shaders on Switch 2 when supported, reducing GPU time and memory bandwidth. Automatically falls back to FP32 if unsupported."},
  {"switch-lsfg-120hz","Frame generation output","Docked, switches the TV to 120 Hz (1440p or 1080p, the TV's 120 Hz mode) while frame generation runs for a 50/60 FPS game, so it is doubled to 120 FPS. Off, the TV keeps its resolution (up to 4K) at 60 Hz."},
#endif
  {"switch-mako-scaler","Post-processing","Open-source MAKO spatial upscaler with edge-directed reconstruction and unsharp masking (Deko3D / Vulkan). Works independently of Lossless.dll."},
  {"switch-mako-sharpness","Post-processing","Adjusts MAKO Scaler sharpening strength from 0% to 100% (default 50%)."},
  {"switch-mako-smaa","Post-processing","Open-source MAKO SMAA 1x HIGH compute anti-aliasing pass (Deko3D / Vulkan). Works independently of Lossless.dll."},
  {"backend-renderer","Display backend","Chooses the Switch renderer. " DEKO3D_NAME " uses the console's native graphics library and is often the fastest. Vulkan (NVK) can help with games that have graphics issues. Both support LSFG and FSR. OpenGL uses native NVC0, while Zink runs OpenGL on NVK as an additional compatibility path."},
  {"switch-gl-thread","Graphics","Runs OpenGL commands on a Mesa worker thread. Applies on next game launch."},
  {"resolution-multiplier","Graphics","Scales the Vita render resolution. Higher values sharpen the image but increase GPU and memory cost."},
#ifdef __SWITCH2__
  {"memory-mapping","Compatibility","Selects how Vulkan sees Vita GPU memory. External host maps the Vita's own memory straight to the GPU (fastest, default). Double buffer keeps a checked copy instead. Disabled turns mapping off entirely, which some games need."},
#endif
  {"high-accuracy","Compatibility","Uses more accurate GPU behavior for games that render incorrectly, at a possible performance cost."},
  {"force-full-precision","Compatibility","Uses full precision for Vulkan shader inputs and outputs, and the Vita's limit for very bright values. It may fix rendering errors, such as the black bike in MotoGP 14, at a performance cost."},
  {"screen-filter","Graphics","Chooses the final image scaling filter. Nearest is sharp, Bilinear is inexpensive, and advanced filters cost more GPU time."},
  {"fsr-sharpness","Graphics","Adjusts FSR sharpening: 0.0 is strongest, 2.0 is softer. The default is 0.8. Requires the FSR screen filter."},
  {"stretch_the_display_area","Graphics","Fills the whole screen instead of preserving the Vita 16:9.4 aspect. The image is distorted, and touch coordinates follow the stretched area."},
  {"v-sync","Graphics","Synchronizes presentation to the display refresh to avoid visible tearing. On drivers that expose only FIFO presentation this remains enabled by the driver."},
  {"anisotropic-filtering","Graphics","Improves texture clarity at oblique angles. Higher levels use additional GPU bandwidth."},
  {"disable-surface-sync","Performance","Skips expensive surface synchronization. The Switch default favors performance, but a game with missing or stale graphics may need it enabled."},
#ifdef __SWITCH2__
  {"texture-cache","Performance","Caches decoded and uploaded textures. Disabling is intended only for graphics troubleshooting."},
#endif
  {"async-pipeline-compilation","Performance","Compiles Vulkan pipelines asynchronously to reduce stalls. Newly encountered effects can appear briefly after compilation."},
  {"show-compile-shaders","Interface","Shows Vita3K's shader compilation indicator while new graphics pipelines are prepared."},
#ifdef __SWITCH2__
  {"shader-cache","Performance","Reuses compiled shaders between sessions to reduce later stutter. Clearing a broken cache is available from the game menu."},
#endif
  {"spirv-shader","Graphics","Uses SPIR-V directly on OpenGL and Zink instead of converting shaders to GLSL."},
  {"import-textures","Modding","Loads replacement textures from Vita3K's texture import directory."},
  {"export-textures","Modding","Dumps textures used by the game for replacement or inspection. This increases SD-card I/O."},
  {"export-as-png","Modding","Writes exported textures as PNG rather than their raw format. PNG is convenient but slower to encode."},
  {"vblank-rate","Compatibility","The vblank rate games see. 60 Hz matches the Vita; 120 Hz can double the frame rate of 30 FPS games but makes some run too fast; Screen follows the display."},
  {"performance-overlay","Diagnostics","Shows the emulator performance overlay while a game is running."},
  {"performance-overlay-detail","Diagnostics","Controls how much timing and performance information the overlay displays."},
  {"performance-overlay-position","Interface","Places the performance overlay in a screen corner or along the top or bottom edge."},
  {"audio-volume","Audio","Sets Vita3K's output volume before it reaches the Switch system volume."},
  {"ngs-enable","Compatibility","Enables emulation of the Vita NGS audio engine used by many games."},
  {"sys-lang","Vita system","Sets the language reported to Vita software. Games that support it may choose matching text and audio."},
  {"sys-button","Vita system","Chooses whether Cross or Circle is reported as the Vita system confirmation button."},
  {"sys-date-format","Vita system","Sets the date format exposed through Vita system parameters."},
  {"sys-time-format","Vita system","Sets the 12-hour or 24-hour clock format exposed to games."},
  {"pstv-mode","Compatibility","Reports a PlayStation TV environment to software. Some games change controls or block unsupported modes."},
  {"http-enable","Network","Allows Vita software to use Vita3K's HTTP networking implementation."},
  {"http-timeout-attempts","Network","Sets how many polling attempts an HTTP operation receives before timing out."},
  {"http-timeout-sleep-ms","Network","Sets the delay between HTTP timeout polling attempts."},
  {"http-read-end-attempts","Network","Sets how many times Vita3K checks for the end of an HTTP response."},
  {"http-read-end-sleep-ms","Network","Sets the delay between HTTP response-end checks."},
  {"psn-signed-in","Network","Reports a signed-in PSN state to games. It does not sign the console into PlayStation Network."},
  {"netcheck-offline","Network","Reports the in-game network check as cancelled so a title falls back to offline play. Fixes games that hang waiting on PlayStation Network services Vita3K does not implement."},
  {"adhoc-addr","Network","Selects the local address index used by Vita ad-hoc networking."},
  {"disable-motion","Controls","Disables Vita motion-sensor input derived from the active Switch controller."},
  {"switch-gyro-source","Controls","Chooses which detached Joy-Con supplies motion. Falls back to the other connected Joy-Con."},
  {"controller-analog-multiplier","Controls","Scales analog stick movement before it is sent to the emulated Vita."},
  {"switch-stick-deadzone","Controls","Ignores small stick movements to reduce drift. Too high a value reduces fine control."},
  {"switch-swap-shoulders","Controls","Swaps L/R with ZL/ZR for Vita buttons, the rear preset and the touch modifier. Custom touch mappings use physical buttons."},
  {"switch-rear-touch","Touch controls","Sends your touches to the rear panel while you hold the chosen button, from one press to the next, or to both panels together. Not used with the rear preset."},
  {"switch-touch-mode","Touch controls","Rear preset maps L2/R2 and L3/R3 to the four rear corners. Custom assigns physical buttons to precise front or rear touch points. Mapped buttons replace their normal Vita button input. The rear preset is inactive in PS TV mode."},
  {"switch-pointer-shortcut","Touch controls","Hold these buttons together for half a second in a game to turn the virtual mouse on or off. The left stick moves it, and A, B or ZR taps. The quick menu has it too."},
  {"switch-touch-bindings","Touch controls","Configure up to eight touch points. Hold a mapped button to keep touching that position, or give the point a swipe direction to slide from it at each press. The same button can press several points, including both panels. Set a point to Unassigned to disable it."},
  {"switch-button-a","Controls","Chooses which Vita face button is produced by Nintendo Switch A."},
  {"switch-button-b","Controls","Chooses which Vita face button is produced by Nintendo Switch B."},
  {"switch-button-x","Controls","Chooses which Vita face button is produced by Nintendo Switch X."},
  {"switch-button-y","Controls","Chooses which Vita face button is produced by Nintendo Switch Y."},
  {"Wrapper/Theme","Launcher appearance","Selects the XMB or Classic launcher appearance. XMB supports an animated background."},
  {"Wrapper/LauncherRotation","Launcher appearance","Rotates the complete launcher interface and touch coordinates in 90-degree steps."},
  {"Wrapper/StartPage","Library layout","Chooses the tab the launcher opens on. The game you played last is selected."},
  {"Wrapper/GridColumns","Library layout","Sets the number of game covers shown across each library page."},
  {"Wrapper/GridRows","Library layout","Sets the number of cover rows shown on each library page."},
  {"Wrapper/ShowGameTitles","Library layout","Shows or hides game names below cover artwork."},
  {"Wrapper/ShowRegionFlags","Library layout","Shows or hides the region flag in the top-left corner of each game cover."},
  {"Wrapper/ShowCustomSettingsBadges","Library layout","Shows or hides the square badge on games that have per-game settings. The settings themselves are not changed."},
  {"Wrapper/ShowCompatBadges","Library layout","Shows or hides the coloured compatibility dot in the bottom-left corner of each cover. Download the database from Library & storage first."},
  {"Wrapper/UiAnimations","Launcher appearance","Enables animated backgrounds, fades, highlight easing, and cover transitions."},
  {"Wrapper/UiSounds","Launcher audio","Enables navigation, confirmation, and back sound effects in the launcher."},
#ifdef __SWITCH2__
  {"Wrapper/JoyConMouse","Launcher input","Lets a Joy-Con set down on a surface move a cursor in the launcher. Turn it off to keep the Joy-Con's shoulder buttons for the launcher only."},
#endif
  {"Wrapper/CheckUpdatesOnStartup","Launcher updates","Checks the official Vita3K-nx GitHub releases in the background when the library opens. Direct HOME shortcut launches skip the check."},
  {"Wrapper/Language","Launcher language","Changes only the SDL launcher's language. Vita system language is configured separately under System."},
  {"Wrapper/SteamGridDBKey","Artwork service","Sets the SteamGridDB API key used for cover and HOME shortcut artwork searches. Leave it empty to remove the key."},
};

static const SettingHelpEntry *settingHelpFor(const Opt &option){
  if(option.key) for(const auto &entry:SETTING_HELP) if(!strcmp(entry.key,option.key)) return &entry;
  return nullptr;
}

static void showHelpCard(const char *section,const char *title,const char *kind,
                         const std::string &description,const char *current,
                         const char *scope){
  constexpr float inset=28;
  const float width=ui::PopupWidth(800);
  std::string metadata=uiText(section&&*section?section:"Settings");
  for(const char *part:{kind,scope}) if(part&&*part&&uiText(part)!=metadata) metadata+="  -  "+uiText(part);
  const std::string heading=uiText(title&&*title?title:"Setting help");
  const auto lines=ui::Wrap(uiText(description.c_str()),width-inset*2,20);
  const int shown=std::min(g_launcherPortrait?16:12,(int)lines.size());
  const bool hasCurrent=current&&*current;
  const float height=118+shown*ui::LineHeight(20)+(hasCurrent?42:0)+20;
  for(;;){
    if(!beginUiFrame())return;
    SDL_Event event;
    while(pollUiEvent(event)){
      pumpStick(event);int tx=0,ty=0;
      if(touchFeed(event,&tx,&ty)==TOUCH_TAP)return;
      if(event.type==SDL_CONTROLLERBUTTONDOWN&&
         (event.cbutton.button==BTN_CONFIRM||event.cbutton.button==BTN_CANCEL||
          event.cbutton.button==BTN_X))return;
    }
    g_page();
    const SDL_FRect box=ui::Popup(width,height);
    ui::Line({box.x+inset,box.y+22,width-inset*2,40},heading,25,ui::INK,-1,true,true);
    ui::Line({box.x+inset,box.y+62,width-inset*2,26},metadata,17,ui::BLUE,-1,true);
    for(int line=0;line<shown;line++)
      ui::Line({box.x+inset,box.y+102+line*ui::LineHeight(20),width-inset*2,ui::LineHeight(20)},lines[line],20,ui::SOFT);
    if(hasCurrent)
      ui::Line({box.x+inset,box.y+height-56,width-inset*2,30},uiText("Current:")+" "+current,20,ui::INK,-1,true);
    drawFooterHints({{"B","Back"}});
    presentUi();waitForNextFrame();
  }
}

static void showOptionHelp(const char *section,const Opt &option,const char *scope){
  char value[128];optValue(option,value,sizeof(value));
  const SettingHelpEntry *help=settingHelpFor(option);
  const char *kind=help?help->kind:"Settings category";
  const std::string description=help?help->text:
    "Opens this Vita3K settings category.";
  showHelpCard(section,option.label,kind,description,
               option.type==OT_SUBMENU?nullptr:value,scope);
}

// A list that drops down from a row.
static int dropdown(const SDL_FRect &row,const char *const *labels,int count,int current,bool localizeChoices) {
  constexpr float itemHeight=44,padding=10,textInset=18,markSpace=34;
  constexpr int textSize=20,maxVisible=8;
  const auto label=[&](int index){ return localizeChoices?tr(labels[index]):labels[index]; };
  float widest=0;
  for(int index=0;index<count;++index) widest=std::max(widest,ui::TextWidth(label(index),textSize));
  SDL_FRect box{};
  box.w=std::ceil(std::clamp(widest+(textInset+padding)*2+markSpace,240.f,std::max(240.f,row.w*.75f)));
  box.x=row.x+row.w-box.w;
  const float bottom=pageBottom()+10,spaceBelow=bottom-(row.y+row.h),spaceAbove=row.y-16;
  const float wanted=std::min(count,maxVisible)*itemHeight+padding*2;
  const bool below=spaceBelow>=wanted||spaceBelow>=spaceAbove;
  const int visible=std::clamp((int)(((below?spaceBelow:spaceAbove)-padding*2)/itemHeight),1,std::min(count,maxVisible));
  box.h=visible*itemHeight+padding*2;
  box.y=below?row.y+row.h+4:row.y-box.h-4;
  int selection=std::clamp(current,0,count-1);
  int top=std::clamp(selection-visible/2,0,std::max(0,count-visible));
  while(beginUiFrame()){
    SDL_Event event;
    navRepeat();
    while(pollUiEvent(event)){
      pumpStick(event);
      int x=0,y=0;
      const TouchKind touch=touchFeed(event,&x,&y);
      if(touchScrollList(touch,selection,top,count,visible)) continue;
      if(touch==TOUCH_TAP){
        const SDL_FRect list{box.x,box.y+padding,box.w,visible*itemHeight};
        return ui::Contains(list,(float)x,(float)y)?top+(int)((y-list.y)/itemHeight):-1;
      }
      if(event.type==SDL_CONTROLLERBUTTONDOWN){
        switch(event.cbutton.button){
          case SDL_CONTROLLER_BUTTON_DPAD_UP: selection=(selection+count-1)%count; break;
          case SDL_CONTROLLER_BUTTON_DPAD_DOWN: selection=(selection+1)%count; break;
          case BTN_CONFIRM: return selection;
          case BTN_CANCEL: return -1;
        }
      }
      if(selection<top) top=selection;
      if(selection>=top+visible) top=selection-visible+1;
    }
    g_page();
    fillRect(0,0,SW,SH,{0,0,0,100});
    ui::Shadow(box,20);
    ui::Round(box,20,ui::POPUP);
    for(int index=top;index<top+visible;++index){
      const SDL_FRect item{box.x+padding,box.y+padding+(index-top)*itemHeight,box.w-padding*2,itemHeight};
      const bool selected=index==selection;
      if(selected) ui::Round(item,12,ui::INK);
      ui::Line({item.x+textInset,item.y,item.w-textInset*2-markSpace,item.h},label(index),textSize,selected?ui::ON_INK:ui::INK,-1,selected);
      if(index==current) ui::Symbol(ui::Icon::Check,item.x+item.w-26,item.y+item.h/2,26,selected?ui::ON_INK:ui::ACCENT);
    }
    if(count>visible){
      const float track=visible*itemHeight,thumb=std::max(24.f,track*visible/count);
      ui::Round({box.x+box.w-7,box.y+padding+(track-thumb)*top/(count-visible),4,thumb},2,ui::ACCENT);
    }
    drawFooterHints({{"A","Select"},{"B","Back"}});
    presentUi();
    waitForNextFrame();
  }
  return -1;
}

// A question with several answers. Returns the one taken, or -1.
static int choicePanel(const char *title,const char *const *labels,int count) {
  constexpr float inset=26,buttonHeight=56,gap=10,top=82;
  const float width=ui::PopupWidth(620),height=top+count*(buttonHeight+gap)-gap+inset;
  const SDL_FRect box=ui::PopupRect(width,height);
  const auto button=[&](int index){
    return SDL_FRect{box.x+inset,box.y+top+index*(buttonHeight+gap),width-inset*2,buttonHeight};
  };
  int sel=0;
  while(beginUiFrame()){
    SDL_Event event;navRepeat();
    while(pollUiEvent(event)){
      pumpStick(event);int tx=0,ty=0;
      if(touchFeed(event,&tx,&ty)==TOUCH_TAP)
        for(int index=0;index<count;index++) if(ui::Contains(button(index),(float)tx,(float)ty)) return index;
      if(event.type!=SDL_CONTROLLERBUTTONDOWN)continue;
      switch(event.cbutton.button){
        case SDL_CONTROLLER_BUTTON_DPAD_UP:sel=(sel+count-1)%count;break;
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN:sel=(sel+1)%count;break;
        case BTN_CONFIRM:return sel;
        case BTN_CANCEL:return -1;
      }
    }
    g_page();
    ui::Popup(width,height);
    ui::Line({box.x+inset,box.y+22,width-inset*2,40},tr(title),25,ui::INK,-1,true,true);
    for(int index=0;index<count;index++) ui::Button(button(index),tr(labels[index]),index==sel);
    drawFooterHints({{"A","Select"},{"B","Back"}});
    presentUi();waitForNextFrame();
  }
  return -1;
}

static std::vector<std::string> splitCsv(const std::string &value){
  std::vector<std::string> out; std::string current;
  for(char c:value){
    if(c==','){ if(!current.empty()) out.push_back(current); current.clear(); }
    else current.push_back(c);
  }
  if(!current.empty()) out.push_back(current);
  return out;
}

static std::string joinCsv(const std::vector<std::string> &values){
  std::string out;
  for(const std::string &value:values){ if(!out.empty()) out+=','; out+=value; }
  return out;
}

// Decrypted firmware modules. The emulator looks for their names in the same case.
static std::vector<std::string> installedModules(){
  std::vector<FolderEntry> entries;
  ListFolder(MODULES_DIR,entries);
  std::vector<std::string> names;
  for(const FolderEntry &entry:entries){
    if(entry.name.size()<=6||entry.name.compare(entry.name.size()-6,6,".suprx")!=0) continue;
    const std::string stem=entry.name.substr(0,entry.name.size()-6);
    // (a comma or a quote would break the saved list)
    if(stem.find_first_of(",\"\r\n")==std::string::npos) names.push_back(stem);
  }
  std::sort(names.begin(),names.end());
  return names;
}

static void moduleListPicker(const Opt &option){
  const std::vector<std::string> modules=installedModules();
  if(modules.empty()){
    modalMessageStatic("Manual module list",
      {"No decrypted modules were found.",
       "Install Vita firmware from Library & storage first."});
    return;
  }

  const std::vector<std::string> chosen=splitCsv(iniGet(option.key,option.def?option.def:""));
  std::vector<char> enabled(modules.size(),0);
  for(size_t i=0;i<modules.size();i++)
    enabled[i]=std::find(chosen.begin(),chosen.end(),modules[i])!=chosen.end()?1:0;
  // Chosen modules that are not installed now stay chosen.
  std::vector<std::string> missing;
  for(const std::string &name:chosen)
    if(std::find(modules.begin(),modules.end(),name)==modules.end()) missing.push_back(name);

  const int count=(int)modules.size();
  int sel=0;
  const SettingsPage open;
  const auto row=[&](int index){
    ui::Row item;
    item.label=modules[index];
    item.kind=ui::Row::Toggle;
    item.on=enabled[index]!=0;
    return item;
  };
  ui::List list;
  const PageScope page([&]{
    const size_t active=std::count(enabled.begin(),enabled.end(),1)+missing.size();
    list.Layout(drawPageFrame(uiText("Manual module list"),{},std::to_string(active)+" / "+std::to_string(count)),count,{},g_rail!=nullptr);
    drawRows(list,sel,row);
  });
  const auto apply=[&]{
    std::vector<std::string> out=missing;
    for(size_t i=0;i<modules.size();i++) if(enabled[i]) out.push_back(modules[i]);
    iniSet(option.key,joinCsv(out).c_str());
  };

  beginScreenFx();
  for(;;){
    if(!beginUiFrame()) return;
    SDL_Event event; navRepeat();
    while(pollUiEvent(event)){
      const RowInput input=rowInput(event,list,count,sel,row);
      if(input.kind==RowInput::Back){ apply(); return; }
      if(input.kind==RowInput::Choose) enabled[sel]=!enabled[sel];
      else if(input.kind==RowInput::Button&&input.value==BTN_Y){
        std::fill(enabled.begin(),enabled.end(),0);
        missing.clear();              // otherwise "clear all" cannot drop stale names
      }
    }
    g_page();
    drawPageHints({{"A","Change"},{"Y","Clear all"},{"B","Done"}});
    drawFadeIn(); presentUi(); waitForNextFrame();
  }
}

static void optChoosePopup(const Opt &o,const SDL_FRect &row) {
  if(o.type!=OT_CHOICE || o.nch<=0) return;
  std::vector<const char*> labels;
  labels.reserve(o.nch);
  const Choice *choices=optChoices(o);
  for(int i=0;i<o.nch;++i)
    labels.push_back(choices[i].label);
  const int idx=dropdown(row,labels.data(),o.nch,choiceIdx(o),true);
  if(idx>=0)
    iniSet(o.key,o.ch[idx].val);
}

// A slider for an option with a range of values.
static void optRangePopup(const Opt &o) {
  int value=std::clamp(atoi(iniGet(o.key,o.def)),o.lo,o.hi);
  const int large=std::max(o.step,(o.hi-o.lo)/20/o.step*o.step);
  constexpr float height=300,inset=40;
  const float width=ui::PopupWidth(800);
  const SDL_FRect box=ui::PopupRect(width,height);
  const float trackX=box.x+inset,trackW=width-inset*2,trackY=box.y+148,buttonW=(trackW-12)/2;
  const SDL_FRect cancel{trackX,box.y+height-82,buttonW,56},apply{trackX+buttonW+12,cancel.y,buttonW,56};
  const auto at=[&](float x){
    const float part=std::clamp((x-trackX)/trackW,0.f,1.f)*(o.hi-o.lo);
    return std::clamp(o.lo+(int)std::lround(part/o.step)*o.step,o.lo,o.hi);
  };
  const auto save=[&]{ iniSet(o.key,std::to_string(value).c_str()); };
  bool dragging=false;
  while(beginUiFrame()){
    SDL_Event event;
    navRepeat();
    while(pollUiEvent(event)){
      pumpStick(event);
      if(event.type==SDL_FINGERDOWN||event.type==SDL_FINGERMOTION||event.type==SDL_FINGERUP){
        float x=0,y=0;
        touchUiPoint(event.tfinger.x,event.tfinger.y,x,y);
        if(event.type==SDL_FINGERDOWN) dragging=x>=trackX-30&&x<=trackX+trackW+30&&std::fabs(y-trackY)<=36;
        if(dragging) value=at(x);
        const bool released=event.type==SDL_FINGERUP;
        touchFeed(event,nullptr,nullptr);
        if(released&&!dragging&&ui::Contains(apply,x,y)){ save(); return; }
        if(released&&!dragging&&ui::Contains(cancel,x,y)) return;
        if(released) dragging=false;
        continue;
      }
      if(event.type!=SDL_CONTROLLERBUTTONDOWN) continue;
      switch(event.cbutton.button){
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT: value-=o.step; break;
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: value+=o.step; break;
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN: case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: value-=large; break;
        case SDL_CONTROLLER_BUTTON_DPAD_UP: case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: value+=large; break;
        case BTN_Y: value=atoi(g_active==&g_game?storeGet(g_global,o.key,o.def):o.def); break;
        case BTN_CONFIRM: save(); return;
        case BTN_CANCEL: return;
      }
      value=std::clamp(value,o.lo,o.hi);
    }
    g_page();
    ui::Popup(width,height);
    const std::string current=std::to_string(value);
    const float valueWidth=ui::TextWidth(current,30)+2;
    ui::Line({trackX,box.y+26,trackW-valueWidth-20,44},tr(o.label),25,ui::INK,-1,true,true);
    ui::Line({trackX+trackW-valueWidth,box.y+26,valueWidth,44},current,30,ui::ACCENT,1);
    ui::Line({trackX,trackY-56,trackW,28},std::to_string(o.lo),17,ui::SOFT);
    ui::Line({trackX,trackY-56,trackW,28},std::to_string(o.hi),17,ui::SOFT,1);
    const float position=(float)(value-o.lo)/std::max(1,o.hi-o.lo);
    ui::Progress({trackX,trackY-5,trackW,10},position);
    ui::Round({trackX+position*trackW-15,trackY-15,30,30},15,ui::INK);
    ui::Button(cancel,tr("Cancel"),false);
    ui::Button(apply,tr("Apply"),true);
    drawFooterHints({{"A","Apply"},{"Y","Reset"},{"B","Cancel"}});
    presentUi();
    waitForNextFrame();
  }
}

// What A does to an option that has its value on its row.
static void optActivate(const Opt &o,const SDL_FRect &row) {
  if(!optEnabled(o)) return;
  if(o.type==OT_CHOICE&&o.nch>2) optChoosePopup(o,row);
  else if(o.type==OT_RANGE) optRangePopup(o);
  else optAdjust(o,1);
}

static const char *const TOUCH_BUTTON_LABELS[] = {
  "Unassigned", "A", "B", "X", "Y", "L", "R", "ZL", "ZR",
  "Left stick click", "Right stick click", "D-pad up", "D-pad down", "D-pad left", "D-pad right", "+", "-"
};
static_assert(std::size(TOUCH_BUTTON_LABELS)==static_cast<size_t>(touch_mapping::Button::Count));
static const char *const TOUCH_SWIPE_LABELS[] = { "Off", "Right", "Left", "Up", "Down" };
static_assert(std::size(TOUCH_SWIPE_LABELS)==static_cast<size_t>(touch_mapping::Swipe::Count));

static void editTouchPoints(const char *ctx){
  using namespace touch_mapping;
  Bindings bindings=parse_bindings(iniGet("switch-touch-bindings",""),shouldersSwapped());
  int selected=0;
  bool dragging=false;
  SDL_FingerID dragFinger=0;
  float remainderX=0.f,remainderY=0.f;
  Uint32 lastTick=SDL_GetTicks();
  // The page has all of the screen: it has its own use for L and R.
  struct FullWidth {
    Rail *rail=std::exchange(g_rail,nullptr);
    ~FullWidth(){ g_rail=rail; }
  } fullWidth;
  const SDL_FRect area=pagePanel();
  constexpr float gap=18,inset=14;
  const SDL_FRect list={area.x,area.y,g_launcherPortrait?area.w:330,g_launcherPortrait?276:area.h};
  const SDL_FRect detail=g_launcherPortrait
    ? SDL_FRect{area.x,list.y+list.h+gap,area.w,area.h-list.h-gap}
    : SDL_FRect{list.x+list.w+gap,area.y,area.w-list.w-gap,area.h};
  const int perColumn=g_launcherPortrait?4:8;
  const float rowH=(list.h-inset*2)/perColumn,columnW=(list.w-inset*2)/(g_launcherPortrait?2:1);
  const auto rowRect=[&](int i){
    return SDL_FRect{list.x+inset+i/perColumn*columnW,list.y+inset+i%perColumn*rowH,columnW,rowH};
  };
  const SDL_FRect buttonField{detail.x+inset,detail.y+inset,(detail.w-inset*2-20)/3,68};
  const SDL_FRect panelField{buttonField.x+buttonField.w+10,buttonField.y,buttonField.w,68};
  const SDL_FRect swipeField{panelField.x+panelField.w+10,buttonField.y,buttonField.w,68};
  constexpr float above=inset+68+16,below=74;
  const float previewH=std::floor(std::min(detail.h-above-below,(detail.w-inset*2)*1088/1920));
  const float previewW=std::floor(previewH*1920/1088);
  const SDL_FRect preview{detail.x+(detail.w-previewW)/2,detail.y+above+(detail.h-above-below-previewH)/2,previewW,previewH};
  const auto pointPosition=[&](const Binding &b){return SDL_FPoint{
    preview.x+b.x*(preview.w-1)/max_x,preview.y+b.y*(preview.h-1)/max_y(Panel::Front)};};
  const auto setPosition=[&](float x,float y){
    auto &b=bindings[selected];
    b.x=std::clamp((int)std::lround((x-preview.x)*(double)max_x/(preview.w-1)),0,max_x);
    b.y=std::clamp((int)std::lround((y-preview.y)*(double)max_y(Panel::Front)/(preview.h-1)),min_y(b.panel),max_y(b.panel));
    remainderX=remainderY=0.f;
  };
  const auto changePanel=[&]{
    auto &b=bindings[selected];
    const int oldMin=min_y(b.panel),oldRange=max_y(b.panel)-oldMin;
    b.panel=b.panel==Panel::Front?Panel::Rear:Panel::Front;
    b.y=min_y(b.panel)+(b.y-oldMin)*(max_y(b.panel)-min_y(b.panel))/oldRange;
    remainderX=remainderY=0.f;
  };
  const PageScope page([&]{
    drawPageFrame(uiText("Touch points"),ctx?ctx:uiText("Touch controls"));
    ui::Round(list,22,ui::TILE);
    ui::Round(detail,22,ui::TILE);
    for(int i=0;i<(int)bindings.size();i++){
      const SDL_FRect row=rowRect(i);const auto &b=bindings[i];
      const bool current=i==selected,used=b.button!=Button::None;
      if(current)ui::Round(row,14,ui::INK);
      ui::Line({row.x+14,row.y,26,row.h},std::to_string(i+1),20,current?ui::ON_INK:ui::BLUE,0,false,true);
      const float x=row.x+52,width=row.w-64,height=ui::LineHeight(20);
      const float y=row.y+(row.h-height-(used?20:0))/2;
      ui::Line({x,y,width,height},tr(TOUCH_BUTTON_LABELS[static_cast<size_t>(b.button)]),20,current?ui::ON_INK:used?ui::INK:ui::SOFT,-1,current);
      if(used)
        ui::Line({x,y+height-4,width,24},uiText(b.panel==Panel::Front?"Front touch":"Rear touch")+"  "+std::to_string(b.x)+", "+std::to_string(b.y)+
                 (b.swipe==Swipe::None?std::string{}:"  "+uiText(TOUCH_SWIPE_LABELS[static_cast<size_t>(b.swipe)])),
                 16,current?ui::ON_INK:ui::SOFT);
    }
    const auto &current=bindings[selected];
    const auto field=[](const SDL_FRect &rect,const char *button,const char *label,const char *value){
      ui::Round(rect,14,ui::BUTTON);
      ui::Glyph(button,rect.x+16,rect.y+21,26);
      ui::Line({rect.x+58,rect.y+9,rect.w-72,22},tr(label),16,ui::SOFT);
      ui::Line({rect.x+58,rect.y+31,rect.w-72,28},tr(value),20,ui::INK,-1,true);
    };
    field(buttonField,"X","Button",TOUCH_BUTTON_LABELS[static_cast<size_t>(current.button)]);
    field(panelField,"Y","Panel",current.panel==Panel::Front?"Front touch":"Rear touch");
    field(swipeField,"-","Swipe",TOUCH_SWIPE_LABELS[static_cast<size_t>(current.swipe)]);
    ui::Round({preview.x-2,preview.y-2,preview.w+4,preview.h+4},12,{180,197,216,120});
    ui::Round(preview,10,ui::POPUP);
    if(current.panel==Panel::Rear){
      const float top=preview.h*min_y(Panel::Rear)/max_y(Panel::Front);
      const float bottom=preview.h*max_y(Panel::Rear)/max_y(Panel::Front);
      ui::Round({preview.x,preview.y,preview.w,top},10,{0,0,0,120});
      ui::Round({preview.x,preview.y+bottom,preview.w,preview.h-bottom},10,{0,0,0,120});
    }
    for(int i=1;i<4;i++){
      ui::Fill({preview.x+preview.w*i/4,preview.y,1,preview.h},{255,255,255,24});
      ui::Fill({preview.x,preview.y+preview.h*i/4,preview.w,1},{255,255,255,24});
    }
    const auto drawPoint=[&](int i){
      const auto &b=bindings[i];
      if(b.panel!=current.panel||(b.button==Button::None&&i!=selected))return;
      const SDL_FPoint p=pointPosition(b);const float size=i==selected?32:26;
      const SDL_FRect circle{p.x-size/2,p.y-size/2,size,size};
      // The way of a swipe, larger towards its end
      for(int dot=1;b.swipe!=Swipe::None&&dot<=6;dot++){
        const SDL_FPoint end=pointPosition(swiped(b,swipe_samples-1));
        const float at=dot/6.f,width=4+8*at;
        SDL_Color color=i==selected?ui::ACCENT:ui::SOFT;color.a=(Uint8)(90+165*at);
        ui::Round({p.x+(end.x-p.x)*at-width/2,p.y+(end.y-p.y)*at-width/2,width,width},width/2,color);
      }
      ui::Round(circle,size/2,i==selected?ui::ACCENT:ui::SOFT);
      ui::Line(circle,std::to_string(i+1),16,ui::ON_INK,0,false,true);
    };
    for(int i=0;i<(int)bindings.size();i++)if(i!=selected)drawPoint(i);
    drawPoint(selected);
    char coordinates[80];snprintf(coordinates,sizeof(coordinates),"X: %d / %d    Y: %d / %d",current.x,max_x,current.y,max_y(current.panel));
    ui::Line({detail.x+inset,preview.y+preview.h+10,detail.w-inset*2,28},coordinates,20,ui::INK,0);
    ui::Line({detail.x+inset,preview.y+preview.h+38,detail.w-inset*2,26},tr("D-pad: 1 pixel / Left stick: move faster"),17,ui::SOFT,0);
  });
  const auto chooseButton=[&]{
    const int choice=dropdown(buttonField,TOUCH_BUTTON_LABELS,(int)std::size(TOUCH_BUTTON_LABELS),
      static_cast<int>(bindings[selected].button),true);
    if(choice>=0)bindings[selected].button=static_cast<Button>(choice);
    lastTick=SDL_GetTicks();g_touch={};
  };
  const auto chooseSwipe=[&]{
    const int choice=dropdown(swipeField,TOUCH_SWIPE_LABELS,(int)std::size(TOUCH_SWIPE_LABELS),static_cast<int>(bindings[selected].swipe),true);
    if(choice>=0)bindings[selected].swipe=static_cast<Swipe>(choice);
    lastTick=SDL_GetTicks();g_touch={};
  };
  g_touch={};beginScreenFx();
  for(;;){
    if(!beginUiFrame())return;
    SDL_Event event;navRepeat(false);
    while(pollUiEvent(event)){
      if(event.type==SDL_FINGERDOWN||event.type==SDL_FINGERMOTION||event.type==SDL_FINGERUP){
        float x=0.f,y=0.f;touchUiPoint(event.tfinger.x,event.tfinger.y,x,y);
        if(event.type==SDL_FINGERDOWN&&!dragging&&ui::Contains(preview,x,y)){
          int nearest=-1;float distance=24*24;
          for(int i=0;i<(int)bindings.size();i++){
            if(bindings[i].button==Button::None||bindings[i].panel!=bindings[selected].panel)continue;
            const SDL_FPoint p=pointPosition(bindings[i]);
            const float d=(x-p.x)*(x-p.x)+(y-p.y)*(y-p.y);
            if(d<distance){nearest=i;distance=d;}
          }
          if(nearest>=0)selected=nearest;
          dragging=true;dragFinger=event.tfinger.fingerId;g_touch={};setPosition(x,y);continue;
        }
        if(dragging&&event.tfinger.fingerId==dragFinger){
          setPosition(x,y);
          if(event.type==SDL_FINGERUP)dragging=false;
          continue;
        }
      }
      int x=0,y=0;
      if(touchFeed(event,&x,&y)==TOUCH_TAP){
        if(y<ui::TOP-8)return;
        if(ui::Contains(buttonField,(float)x,(float)y))chooseButton();
        else if(ui::Contains(panelField,(float)x,(float)y))changePanel();
        else if(ui::Contains(swipeField,(float)x,(float)y))chooseSwipe();
        else for(int i=0;i<(int)bindings.size();i++)if(ui::Contains(rowRect(i),(float)x,(float)y)){
          selected=i;remainderX=remainderY=0.f;break;
        }
        continue;
      }
      if(event.type!=SDL_CONTROLLERBUTTONDOWN)continue;
      auto &b=bindings[selected];
      switch(event.cbutton.button){
        case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:selected=(selected+(int)slot_count-1)%(int)slot_count;break;
        case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:selected=(selected+1)%(int)slot_count;break;
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT:b.x=std::max(0,b.x-1);break;
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:b.x=std::min(max_x,b.x+1);break;
        case SDL_CONTROLLER_BUTTON_DPAD_UP:b.y=std::max(min_y(b.panel),b.y-1);break;
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN:b.y=std::min(max_y(b.panel),b.y+1);break;
        case BTN_X:chooseButton();break;
        case BTN_Y:changePanel();break;
        case SDL_CONTROLLER_BUTTON_BACK:chooseSwipe();break;
        case SDL_CONTROLLER_BUTTON_START:bindings=rear_preset(shouldersSwapped());break;
        case BTN_CONFIRM:iniSet("switch-touch-bindings",serialize(bindings).c_str());return;
        case BTN_CANCEL:return;
      }
      remainderX=remainderY=0.f;
    }
    const Uint32 now=SDL_GetTicks();
    const float elapsed=std::min(0.05f,(now-lastTick)/1000.f);lastTick=now;
    const auto velocity=[](Sint16 axis){const int magnitude=std::abs((int)axis);
      return magnitude<=8000?0.f:std::copysign((magnitude-8000)/24767.f*1000.f,(float)axis);};
    const float vx=g_pad?velocity(SDL_GameControllerGetAxis(g_pad,SDL_CONTROLLER_AXIS_LEFTX)):0.f;
    const float vy=g_pad?velocity(SDL_GameControllerGetAxis(g_pad,SDL_CONTROLLER_AXIS_LEFTY)):0.f;
    const bool moving=!dragging&&(vx!=0.f||vy!=0.f);
    if(moving){
      auto &b=bindings[selected];remainderX+=vx*elapsed;remainderY+=vy*elapsed;
      const int dx=(int)remainderX,dy=(int)remainderY;remainderX-=dx;remainderY-=dy;
      b.x=std::clamp(b.x+dx,0,max_x);b.y=std::clamp(b.y+dy,min_y(b.panel),max_y(b.panel));
    }
    g_page();
    drawFooterHints({{"L/R","Point"},{"X","Button"},{"Y","Panel"},{"-","Swipe"},{"+","Reset"},{"A","Save"},{"B","Cancel"}});
    drawFadeIn();presentUi();waitForNextFrame(moving);
  }
}

// The buttons held now, as bits of touch_mapping::Button
static uint32_t heldButtons(){
  using touch_mapping::Button;
  static constexpr std::pair<SDL_GameControllerButton,Button> BUTTONS[]={
    {BTN_CONFIRM,Button::A},{BTN_CANCEL,Button::B},{BTN_X,Button::X},{BTN_Y,Button::Y},
    {SDL_CONTROLLER_BUTTON_LEFTSHOULDER,Button::L},{SDL_CONTROLLER_BUTTON_RIGHTSHOULDER,Button::R},
    {SDL_CONTROLLER_BUTTON_LEFTSTICK,Button::StickL},{SDL_CONTROLLER_BUTTON_RIGHTSTICK,Button::StickR},
    {SDL_CONTROLLER_BUTTON_DPAD_UP,Button::Up},{SDL_CONTROLLER_BUTTON_DPAD_DOWN,Button::Down},
    {SDL_CONTROLLER_BUTTON_DPAD_LEFT,Button::Left},{SDL_CONTROLLER_BUTTON_DPAD_RIGHT,Button::Right},
    {SDL_CONTROLLER_BUTTON_START,Button::Plus},{SDL_CONTROLLER_BUTTON_BACK,Button::Minus},
  };
  uint32_t held=0;
  if(!g_pad) return held;
  for(const auto &[button,bit]:BUTTONS) if(SDL_GameControllerGetButton(g_pad,button)) held|=touch_mapping::button_bit(bit);
  if(SDL_GameControllerGetAxis(g_pad,SDL_CONTROLLER_AXIS_TRIGGERLEFT)>18000) held|=touch_mapping::button_bit(Button::ZL);
  if(SDL_GameControllerGetAxis(g_pad,SDL_CONTROLLER_AXIS_TRIGGERRIGHT)>18000) held|=touch_mapping::button_bit(Button::ZR);
#ifdef __SWITCH2__
  // These click while the Joy-Con mouse is in use
  if(joyConMouseInUse())
    for(const Button click:{Button::L,Button::R,Button::ZL,Button::ZR}) held&=~touch_mapping::button_bit(click);
#endif
  return held;
}

// Asks for a shortcut's buttons. None after a while without a press: every button can be one of them.
static uint32_t pickShortcut(const char *title){
  constexpr float inset=36,buttonHeight=56;
  constexpr int textSize=20;
  constexpr Uint32 patience=6000;
  const float width=ui::PopupWidth(680);
  auto lines=ui::Wrap(tr("Hold the buttons you want together, then let go."),width-inset*2,textSize);
  lines.push_back(tr("Press nothing to cancel."));
  const float textHeight=lines.size()*ui::LineHeight(textSize),height=78+textHeight+104+buttonHeight+30;
  const SDL_FRect box=ui::PopupRect(width,height);
  const SDL_FRect chosen{box.x+inset,box.y+78+textHeight+18,width-inset*2,68};
  const SDL_FRect cancel{box.x+(width-240)/2,box.y+height-buttonHeight-26,240,buttonHeight};
  touch_mapping::ShortcutPick pick;
  Uint32 lastHeld=SDL_GetTicks();
  while(beginUiFrame()){
    SDL_Event event;
    while(pollUiEvent(event)){
      int x=0,y=0;
      if(touchFeed(event,&x,&y)==TOUCH_TAP&&ui::Contains(cancel,(float)x,(float)y)) return 0;
    }
    const uint32_t held=heldButtons();
    if(pick.update(held)) return pick.buttons;
    if(held) lastHeld=SDL_GetTicks();
    else if(SDL_GetTicks()-lastHeld>patience) return 0;
    g_page();
    ui::Popup(width,height);
    ui::Line({box.x+inset,box.y+22,width-inset*2,40},tr(title),25,ui::INK,0,true,true);
    for(size_t line=0;line<lines.size();line++)
      ui::Line({box.x+inset,box.y+70+line*ui::LineHeight(textSize),width-inset*2,ui::LineHeight(textSize)},lines[line],textSize,ui::SOFT,0);
    if(pick.refused()) ui::Line(chosen,tr("L + R + Plus opens the quick menu."),textSize,ui::INK,0,true);
    else if(pick.buttons) ui::Line(chosen,touch_mapping::shortcut_label(pick.buttons,LauncherLocalization::Translate),32,ui::ACCENT,0,true,true);
    ui::Button(cancel,tr("Cancel"),false);
    drawFooterHints({});
    presentUi();waitForNextFrame(true);
  }
  return 0;
}

static void chooseShortcut(const Opt &option,const SDL_FRect &row){
  const std::string current=touch_mapping::serialize_shortcut(touch_mapping::parse_shortcut(iniGet(option.key,option.def)));
  std::vector<std::string> values{"off",option.def};
  if(std::find(values.begin(),values.end(),current)==values.end()) values.push_back(current);
  std::vector<std::string> names;
  for(const std::string &value:values) names.push_back(shortcutLabel(value));
  names.push_back(tr("Other buttons"));
  std::vector<const char*> labels;
  for(const std::string &name:names) labels.push_back(name.c_str());
  const int choice=dropdown(row,labels.data(),(int)labels.size(),(int)(std::find(values.begin(),values.end(),current)-values.begin()));
  if(choice>=0&&choice<(int)values.size()) iniSet(option.key,values[choice].c_str());
  else if(choice>=0)
    if(const uint32_t buttons=pickShortcut(option.label)) iniSet(option.key,touch_mapping::serialize_shortcut(buttons).c_str());
}

static int s_setSel[2][SCR_COUNT]{};   // per-screen position, remembered across re-entry
// Whether LSFG 4 runs: a Lossless.dll that still has half precision is older, and runs LSFG 3.1 instead.
// LSFG 4 has no lighter shaders, so Performance mode does nothing for it.
static bool lsfg4Runs() {
  return !strcmp(iniGet("switch-lsfg-model","3"),"4") && !lsfgDllHasFp16();
}

static void runSettings(int scr,const char *ctx) {
  const Screen &source=g_screens[scr];
  std::vector<Opt> options;
  std::string shownBackend;
  std::string shownFgMode;
  bool shownLsfgOn=false;
  bool shownLsfg4=false;
  bool shownMakoScalerOn=false;
  int &sel=s_setSel[g_active==&g_global?0:1][scr];
  auto refreshOptions=[&]{
    const char *backend=iniGet("backend-renderer",DEFAULT_BACKEND);
    const bool lsfgOn=!strcmp(iniGet("switch-lsfg-enabled","false"),"true");
    const bool lsfg4=lsfg4Runs();
    const bool makoScalerOn=!strcmp(iniGet("switch-mako-scaler","false"),"true");
    const char *fgMode=!strcmp(iniGet("switch-lsfg-mode","adaptive"),"fixed")?"fixed":"adaptive";
    if(!options.empty() && shownBackend==backend && shownFgMode==fgMode
       && shownLsfgOn==lsfgOn && shownLsfg4==lsfg4 && shownMakoScalerOn==makoScalerOn) return;
    const char *selectedKey=sel>=0 && sel<(int)options.size()?options[sel].key:nullptr;
    shownBackend=backend;
    shownFgMode=fgMode;
    shownLsfgOn=lsfgOn;
    shownLsfg4=lsfg4;
    shownMakoScalerOn=makoScalerOn;
    options.clear();
    for(int i=0;i<source.n;i++){
      const Opt &o=source.opts[i];
      if(g_active!=&g_global && isGlobalOption(o)) continue;
      if(o.key && !strcmp(o.key,"switch-gl-thread") &&
         shownBackend!="OpenGL" && shownBackend!="Zink") continue;
      if(o.key && (!strcmp(o.key,"switch-lsfg-model") || !strcmp(o.key,"switch-lsfg-mode") || !strcmp(o.key,"switch-lsfg-multiplier") ||
                   !strcmp(o.key,"switch-lsfg-target-fps") || !strcmp(o.key,"switch-lsfg-flow-scale") ||
                   !strcmp(o.key,"switch-lsfg-performance") || !strcmp(o.key,"switch-lsfg-fp16") ||
                   !strcmp(o.key,"switch-lsfg-120hz")) && !shownLsfgOn) continue;
      if(o.key && !strcmp(o.key,"switch-lsfg-fp16") && !lsfgDllHasFp16()) continue;
      if(o.key && !strcmp(o.key,"switch-lsfg-performance") && shownLsfg4) continue;
      if(o.key && !strcmp(o.key,"switch-lsfg-multiplier") && shownFgMode!="fixed") continue;
      if(o.key && !strcmp(o.key,"switch-lsfg-target-fps") && shownFgMode=="fixed") continue;
      if(o.key && !strcmp(o.key,"switch-mako-sharpness") && !shownMakoScalerOn) continue;
      options.push_back(o);
    }
    if(selectedKey) for(int i=0;i<(int)options.size();i++)
      if(options[i].key && !strcmp(options[i].key,selectedKey)){sel=i;break;}
    sel=std::clamp(sel,0,(int)options.size()-1);
  };
  refreshOptions();
  while(sel<(int)options.size()-1 && !optEnabled(options[sel])) sel++;   // start on the first enabled row
  const SettingsPage open;
  ui::List list;
  const auto row=[&](int index){ return optionRow(options[index]); };
  const PageScope page([&]{
    list.Layout(drawPageFrame(tr(source.title),ctx?ctx:""),(int)options.size(),{},g_rail!=nullptr);
    drawRows(list,sel,row);
  });
  for(;;){
    if(!beginUiFrame()||railLeaving()) return;
    SDL_Event e;
    navRepeat();
    while(pollUiEvent(e)){
      refreshOptions();
      const RowInput input=rowInput(e,list,(int)options.size(),sel,row);
      if(input.kind==RowInput::Back) return;
      const Opt o=options[sel];
      if(input.kind==RowInput::Step) optAdjust(o,input.value);
      else if(input.kind==RowInput::Choose){
        if(o.type==OT_SUBMENU) runSettings(o.sub,ctx);
        else if(o.type==OT_MULTI) moduleListPicker(o);
        else if(o.type==OT_TEXT) editTouchPoints(ctx);
        else if(o.type==OT_SHORTCUT) chooseShortcut(o,list.RowRect(sel));
        else optActivate(o,list.RowRect(sel));
        if(railLeaving()) return;
      }
      else if(input.kind==RowInput::Button&&input.value==BTN_X)
        showOptionHelp(source.title,o,ctx&&*ctx?"Per-game override":"Global Vita3K setting");
      else if(input.kind==RowInput::Button&&input.value==BTN_Y&&resetOption(o))
        toastStatic(g_active==&g_game?"Setting reset to global":"Setting reset to default");
    }
    refreshOptions();
    g_page();
    drawPageHints(optionHints(options[sel]));
    drawFadeIn();
    presentUi();
    waitForNextFrame();
  }
}
// What the settings leave to main()
static bool g_rescanAfterSettings=false;
static bool g_pendingInstall=false;

static std::string joinPath(const std::string &base,const std::string &name){
  std::string result=base;
  if(!result.empty()&&result.back()=='/')result.pop_back();
  return result+"/"+name;
}

static std::string normalizeLocationPath(const std::string &input){
  std::string path=trim(input);if(path.empty())return {};
  std::string output;output.reserve(path.size()+1);bool slash=false;
  for(char c:path){
    if(c=='\\')c='/';
    if(c=='/'){if(slash)continue;slash=true;}else slash=false;
    output+=c;
  }
  size_t colon=output.find(':');
  if(colon!=std::string::npos&&colon+1==output.size())output+='/';
  const size_t minimum=colon==std::string::npos?1:colon+2;
  while(output.size()>minimum&&output.back()=='/')output.pop_back();
  return output;
}

static std::string pathIdentity(const std::string &path){return foldedKey(normalizeLocationPath(path));}

static bool filesystemRoot(const std::string &path){
  const std::string normalized=normalizeLocationPath(path);const size_t colon=normalized.find(':');
  if(colon==std::string::npos)return normalized=="/";
  for(size_t index=colon+1;index<normalized.size();index++)if(normalized[index]!='/')return false;
  return true;
}

static std::string parentFolder(const std::string &path){
  const std::string normalized=normalizeLocationPath(path);if(filesystemRoot(normalized))return {};
  const size_t slash=normalized.find_last_of('/');if(slash==std::string::npos)return {};
  const size_t colon=normalized.find(':');
  if(colon!=std::string::npos&&slash<=colon+1)return normalized.substr(0,colon+2);
  return normalized.substr(0,slash);
}

static std::string fileNameOf(const std::string &path){
  const std::string normalized=normalizeLocationPath(path);const size_t slash=normalized.find_last_of('/');
  return slash==std::string::npos?normalized:normalized.substr(slash+1);
}

static std::string deviceOf(const std::string &path){
  const size_t colon=path.find(':');return foldedKey(colon==std::string::npos?std::string{}:path.substr(0,colon));
}

static bool pathAtOrBelow(const std::string &path,const std::string &root){
  const std::string candidate=pathIdentity(path),base=pathIdentity(root);
  if(base.empty()||candidate.size()<base.size()||candidate.compare(0,base.size(),base)!=0)return false;
  return candidate.size()==base.size()||base.back()=='/'||candidate[base.size()]=='/';
}

static std::string humanBytes(uint64_t value) {
  static const char *units[]={"B","KiB","MiB","GiB","TiB"};
  double amount=(double)value;
  size_t unit=0;
  while(amount>=1024.0&&unit+1<sizeof(units)/sizeof(*units)){ amount/=1024.0; unit++; }
  char text[64];
  snprintf(text,sizeof(text),unit==0?"%.0f %s":"%.1f %s",amount,units[unit]);
  return text;
}

struct TaskView { std::string title,detail; double progress=-1; std::string amount; };

// Runs a task on a worker thread behind what view() tells. B sets cancel, if there is one.
static void runTask(const std::function<void()> &task,std::atomic_bool *cancel,const std::function<TaskView()> &view) {
  const StayAwake awake;
  std::atomic_bool complete{false};
  appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad);
  std::thread worker([&]{ task(); complete=true; wakeUi(); });
  while(!complete){
    if(!beginUiFrame()){ if(cancel) *cancel=true; waitForNextFrame(); continue; }
    SDL_Event event;
    while(pollUiEvent(event)){
      pumpStick(event);
      int tx=0,ty=0;
      touchFeed(event,&tx,&ty);
      if(cancel&&event.type==SDL_CONTROLLERBUTTONDOWN&&event.cbutton.button==BTN_CANCEL) *cancel=true;
    }
    const bool cancelled=cancel&&*cancel;
    const TaskView shown=view();
    drawStatus(shown.title,cancelled?uiText("Cancelling..."):shown.detail,shown.progress,shown.amount);
    if(cancel&&!cancelled) drawFooterHints({{"B","Cancel"}});
    else drawLauncherMark();
    presentUi();
    waitForNextFrame(false,100);
  }
  worker.join();
  appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
}

static void runBusyTask(const std::string &title,const std::string &detail,const std::function<void()> &task,
                        std::atomic_bool *cancel=nullptr,const std::function<std::string()> &progress={}) {
  runTask(task,cancel,[&]{ return TaskView{uiText(title.c_str()),progress?progress():uiText(detail.c_str()),-1,{}}; });
}

// True when it has not been cancelled.
template <typename Work>
static bool runCancellableTask(const std::string &title,const std::string &detail,Work work,
                               const std::function<std::string()> &progress={}) {
  std::atomic_bool cancel{false};
  runBusyTask(title,detail,[&]{ work(cancel); },&cancel,progress);
  return !cancel;
}

// Runs work, which makes the copy.
static void runTransfer(FileCopy &copy,const std::string &title,const std::function<void()> &work) {
  runTask(work,&copy.cancelled,[&]{
    const uint64_t total=copy.total,done=std::min<uint64_t>(copy.done,total);
    char amount[96];
    snprintf(amount,sizeof(amount),"%d%%  -  %.1f / %.1f MiB",total?(int)(done*100/total):0,done/1048576.0,total/1048576.0);
    const std::string item=copy.Item();
    return TaskView{title,item.empty()?uiText("Preparing transfer..."):item,total?(double)done/total:0.0,amount};
  });
}

static bool mountSmbWithUi(const Vita3KLauncher::Storage::SmbShare &share){
  if(!g_networkReady){
    modalMessageStatic("Network unavailable",{"Network services could not be initialized."});
    return false;
  }
  std::string error;
  bool mounted=false;
  const std::string name=share.name.empty()?share.server:share.name;
  if(runCancellableTask("Connecting SMB share",name,[&](const std::atomic_bool &cancel){
    mounted=Vita3KLauncher::Storage::MountSmb(share,&error,&cancel);
  })&&!mounted) modalMessage("SMB connection failed",{name,uiText(error.c_str())});
  return mounted;
}

// ---------------------------------------------------------------------------
// Installing. The emulator's installer has neither USB drives nor network shares: files from there are copied to
// install/ first. Packages and archives on the SD card are read where they are.
// ---------------------------------------------------------------------------
enum class ImportType { Package, License, Firmware, Archive };
struct ImportFile { std::string path,name; ImportType type; };

static std::string fileExtension(const std::string &name){
  const size_t dot=name.find_last_of('.');
  return dot==std::string::npos?std::string{}:foldedKey(name.substr(dot));
}

static std::optional<ImportType> importType(const std::string &name){
  const std::string extension=fileExtension(name);
  if(extension==".pkg") return ImportType::Package;
  if(extension==".pup") return ImportType::Firmware;
  if(extension==".rif"||extension==".bin") return ImportType::License;   // (work.bin)
  if(extension==".vpk"||extension==".zip"||extension==".7z"||extension==".vci") return ImportType::Archive;
  return {};
}

// Why a file can't be installed, or nullptr.
static const char *checkImport(const ImportFile &file){
  struct stat info{};
  unsigned char header[8]{};
  FILE *input=fopen(file.path.c_str(),"rb");
  const bool read=input&&fstat(fileno(input),&info)==0&&S_ISREG(info.st_mode)&&fread(header,1,sizeof(header),input)==sizeof(header);
  if(input) fclose(input);
  if(!read) return "Could not read the selected source file.";
  switch(file.type){
    case ImportType::Package:
      return memcmp(header,"\x7fPKG",4)?"The selected file does not contain a valid Vita PKG header.":nullptr;
    case ImportType::License:
      return info.st_size!=512?"A Vita work.bin/.rif license must be exactly 512 bytes.":nullptr;
    case ImportType::Firmware:
      return memcmp(header,"SCEUF",5)||info.st_size<(1<<20)||info.st_size>(512LL<<20)?
        "The selected file does not contain a valid Vita firmware PUP header.":nullptr;
    case ImportType::Archive: {
      const std::string extension=fileExtension(file.name);
      const bool zip=header[0]=='P'&&header[1]=='K'&&(header[2]==0x03||header[2]==0x05||header[2]==0x07);
      const bool sevenZip=!memcmp(header,"7z\xBC\xAF\x27\x1C",6);
      return extension==".vci"||(extension==".7z"?sevenZip:zip)?nullptr:"The selected file is not a readable Vita archive.";
    }
  }
  return nullptr;
}

// Of a package, or of a license. Empty when it has none.
static std::string readContentId(const ImportFile &file){
  char id[37]{};
  FILE *input=fopen(file.path.c_str(),"rb");
  if(!input) return {};
  const bool read=fseek(input,file.type==ImportType::Package?0x30:0x10,SEEK_SET)==0&&fread(id,1,36,input)==36;
  fclose(input);
  return read&&std::all_of(id,id+36,[](unsigned char c){ return isalnum(c)||c=='-'||c=='_'; })?id:"";
}

// The licenses beside a package that are for it. Beside an archive, whose package isn't known: all of them.
static std::vector<ImportFile> findLicenses(const ImportFile &file,const std::string &contentId){
  const std::string folder=parentFolder(file.path);
  std::vector<FolderEntry> entries;
  ListFolder(folder,entries);
  std::vector<ImportFile> licenses;
  for(const FolderEntry &entry:entries){
    if(!entry.file||entry.size!=512||importType(entry.name)!=ImportType::License) continue;
    const ImportFile license{joinPath(folder,entry.name),entry.name,ImportType::License};
    if(file.type==ImportType::Archive?foldedKey(entry.name)=="work.bin"||fileExtension(entry.name)==".rif":
       readContentId(license)==contentId) licenses.push_back(license);
  }
  return licenses;
}

// For a package without a license: the key that the installer makes one of. False: don't install.
static bool askForZrif(std::string &zrif){
  static const char *choices[]={"Enter the zRIF license key","Install without a license","Cancel"};
  const int choice=choicePanel("No license found for this package",choices,3);
  if(choice!=0) return choice==1;
  std::vector<char> typed(2048);
  if(!promptTextAdvanced("zRIF license key","",typed.data(),typed.size(),false,false)) return false;
  zrif=trim(typed.data());
  if(zrif.empty()) modalMessageStatic("No key entered",{"Nothing was entered, so the package was not staged."});
  return !zrif.empty();
}

// Copies files to install/. What has been copied goes again when one of them fails.
static bool stageImports(const std::vector<ImportFile> &files){
  FileCopy copy;
  bool staged=true;
  runTransfer(copy,uiText("Importing"),[&]{
    std::vector<std::string> copied;
    for(const ImportFile &file:files){
      const std::string destination=joinPath(INSTALL_DIR,file.name);
      if(pathIdentity(file.path)==pathIdentity(destination)) continue;
      copy.done=0;
      staged=copy.Run(file.path,destination);
      if(!staged) break;
      copied.push_back(destination);
    }
    if(!staged) for(const std::string &path:copied) remove(path.c_str());
  });
  if(!staged){
    if(copy.cancelled) toastStatic("Import cancelled");
    else modalMessage("Import failed",{uiText(copy.Error().c_str())});
  }
  return staged;
}

// Starts the installer when the launcher closes. target: a file or a folder. Empty: everything in install/.
static bool requestInstall(const std::string &target,const std::string &zrif={}){
  const auto leave=[](const char *path,const std::string &text){
    return text.empty()?remove(path)==0||errno==ENOENT:writeAtomicText(path,text+"\n");
  };
  if(!leave(INSTALL_TARGET,target)||!leave(INSTALL_ZRIF,zrif)){
    modalMessageStatic("Import failed",{"The one-shot installer request could not be written."});
    return false;
  }
  toastStatic("Starting Vita3K installer");
  g_pendingInstall=true;
  return true;
}

static bool installFile(ImportFile file){
  const bool onCard=file.path.rfind("sdmc:/",0)==0;
  const char *error=nullptr;
  std::string contentId;
  bool needsLicense=false;
  std::vector<ImportFile> files{file};   // with its licenses
  const auto examine=[&]{
    error=checkImport(file);
    if(error||file.type==ImportType::License||file.type==ImportType::Firmware) return;
    if(file.type==ImportType::Package){
      contentId=readContentId(file);
      needsLicense=contentId.empty()||
        !regularFileExists("sdmc:/switch/vita3k/vita/ux0/license/"+contentId.substr(7,9)+"/"+contentId+".rif");
    }else if(fileExtension(file.name)!=".7z"){
      // (now, and not after minutes of unpacking)
      const ArchiveContents contents=archive_inspect(file.path);
      needsLicense=contents.readable&&contents.package&&!contents.license&&!contents.app_content;
    }
    if(!needsLicense) return;
    const std::vector<ImportFile> licenses=findLicenses(file,contentId);
    files.insert(files.end(),licenses.begin(),licenses.end());
    needsLicense=licenses.empty();
  };
  if(onCard) examine();
  else runBusyTask("Reading the file...",file.name,examine);
  if(error){
    modalMessageStatic("Import failed",{error});
    return false;
  }
  if(file.type==ImportType::Firmware){
    static const char *roles[]={"Pre-install firmware","System firmware","System data / font"};
    const int role=choicePanel("Choose PUP role",roles,3);
    if(role<0) return false;
    file.name=FIRMWARE_PUP_NAMES[role];
    if(!stageImports({file})) return false;
    std::vector<std::string> missing;
    if(firmware_local_files_present(&missing))
      return confirmBoxStatic("Firmware files ready",{"All three Vita firmware PUPs are staged.","","Start the Vita3K installer now?"})&&requestInstall({});
    std::vector<std::string> lines={uiText("Imported as:")+" "+file.name,"",uiText("Still needed:")};
    for(const std::string &name:missing) lines.push_back("   "+name);
    modalMessage("Firmware PUP imported",lines);
    return false;
  }

  std::string zrif;
  if(needsLicense&&!askForZrif(zrif)) return false;
  const bool inPlace=onCard&&file.type!=ImportType::License;
  if(!inPlace&&!stageImports(files)) return false;
  return requestInstall(file.type==ImportType::License?"":inPlace?file.path:joinPath(INSTALL_DIR,file.name),zrif);
}

// What imports that were cut off have left: a part of a new file, or the file it was to replace.
static void cleanInstallFolder(){
  std::vector<FolderEntry> entries;
  ListFolder(INSTALL_DIR,entries);
  for(const FolderEntry &entry:entries){
    const std::string path=joinPath(INSTALL_DIR,entry.name),extension=fileExtension(entry.name);
    const auto endsWith=[&](const std::string &end){ return path.size()>end.size()&&!path.compare(path.size()-end.size(),end.size(),end); };
    if(extension==".nx-part"||endsWith(".PUP.part")||endsWith(".import.tmp")) remove(path.c_str());
    for(const std::string backup:{".nx-old",".import.old"}) if(endsWith(backup)){
      const std::string original=path.substr(0,path.size()-backup.size());
      if(regularFileExists(original)) remove(path.c_str());
      else rename(path.c_str(),original.c_str());
    }
  }
}

static std::vector<std::string> loadFavoriteFolders(){
  std::vector<std::string> paths;std::unordered_set<std::string> seen;
  const int count=std::max(0,std::min(24,atoi(storeGet(g_global,"Browser/FavoriteCount","0"))));
  for(int index=0;index<count;index++){
    const std::string key="Browser/Favorite"+std::to_string(index);
    std::string path=normalizeLocationPath(storeGet(g_global,key.c_str(),""));
    if(!path.empty()&&seen.insert(pathIdentity(path)).second)paths.push_back(std::move(path));
  }
  return paths;
}

static void saveFavoriteFolders(const std::vector<std::string> &input){
  std::vector<std::string> paths;std::unordered_set<std::string> seen;
  for(const std::string &entry:input){
    std::string path=normalizeLocationPath(entry);
    if(!path.empty()&&seen.insert(pathIdentity(path)).second&&paths.size()<24)paths.push_back(std::move(path));
  }
  storeRemovePrefix(g_global,"Browser/Favorite");
  storeSet(g_global,"Browser/FavoriteCount",std::to_string(paths.size()).c_str());
  for(size_t index=0;index<paths.size();index++){
    const std::string key="Browser/Favorite"+std::to_string(index);
    storeSet(g_global,key.c_str(),paths[index].c_str());
  }
  storeSave(g_global,LAUNCHER_INI);
}

static std::vector<Vita3KLauncher::Storage::SmbShare> loadSmbSharesFromStore(){
  using Vita3KLauncher::Storage::SmbShare;
  std::vector<SmbShare> shares;std::unordered_set<std::string> ids;
  const int count=std::max(0,std::min(8,atoi(storeGet(g_global,"Storage/SmbCount","0"))));
  for(int index=0;index<count;index++){
    const std::string prefix="Storage/Smb"+std::to_string(index);
    SmbShare share;
    share.id=storeGet(g_global,(prefix+"Id").c_str(),"");
    share.name=storeGet(g_global,(prefix+"Name").c_str(),"");
    share.server=storeGet(g_global,(prefix+"Server").c_str(),"");
    share.share=storeGet(g_global,(prefix+"Share").c_str(),"");
    share.path=storeGet(g_global,(prefix+"Path").c_str(),"");
    share.user=storeGet(g_global,(prefix+"User").c_str(),"");
    share.password=storeGet(g_global,(prefix+"Password").c_str(),"");
    share.domain=storeGet(g_global,(prefix+"Domain").c_str(),"");
    const char *automatic=storeGet(g_global,(prefix+"AutoMount").c_str(),"true");
    share.auto_mount=!strcmp(automatic,"true")||!strcmp(automatic,"1");
    if(!Vita3KLauncher::Storage::SmbRootPath(share.id).empty()&&!share.server.empty()&&
       !share.share.empty()&&ids.insert(share.id).second)shares.push_back(std::move(share));
  }
  return shares;
}

static void stopStorageWorker(){
  g_storageWorkerCancel.store(true,std::memory_order_release);
  if(g_storageWorker.joinable())g_storageWorker.join();
}

static void startStorageWorker(){
  stopStorageWorker();
  g_storageWorkerCancel.store(false,std::memory_order_release);
  const auto shares=loadSmbSharesFromStore();
  const bool networkReady=g_networkReady;
  g_storageWorker=std::thread([shares,networkReady]{
    Vita3KLauncher::Storage::InitializeUsb();
    if(networkReady)for(const auto &share:shares){
      if(g_storageWorkerCancel.load(std::memory_order_acquire))break;
      if(!share.auto_mount)continue;
      std::string error;
      Vita3KLauncher::Storage::MountSmb(share,&error,&g_storageWorkerCancel);
    }
    wakeUi();
  });
}

static void saveSmbShares(const std::vector<Vita3KLauncher::Storage::SmbShare> &shares){
  storeRemovePrefix(g_global,"Storage/Smb");
  storeSet(g_global,"Storage/SmbCount",std::to_string(shares.size()).c_str());
  for(size_t index=0;index<shares.size();index++){
    const auto &share=shares[index];const std::string prefix="Storage/Smb"+std::to_string(index);
    storeSet(g_global,(prefix+"Id").c_str(),share.id.c_str());
    storeSet(g_global,(prefix+"Name").c_str(),share.name.c_str());
    storeSet(g_global,(prefix+"Server").c_str(),share.server.c_str());
    storeSet(g_global,(prefix+"Share").c_str(),share.share.c_str());
    storeSet(g_global,(prefix+"Path").c_str(),share.path.c_str());
    storeSet(g_global,(prefix+"User").c_str(),share.user.c_str());
    storeSet(g_global,(prefix+"Password").c_str(),share.password.c_str());
    storeSet(g_global,(prefix+"Domain").c_str(),share.domain.c_str());
    storeSet(g_global,(prefix+"AutoMount").c_str(),share.auto_mount?"true":"false");
  }
  storeSave(g_global,LAUNCHER_INI);
}

struct FileClipboard{std::string path;bool move=false;};
static FileClipboard g_fileClipboard;

static bool safeVitaTitleId(const std::string &value){
  return !value.empty()&&value.size()<=32&&
    std::all_of(value.begin(),value.end(),[](unsigned char c){
      return std::isalnum(c)||c=='_'||c=='-';
    });
}

static std::string forwarderTitleId(const std::string &argument){
  std::string candidate=normalizeLocationPath(argument);
  std::string titleId;
  if(safeVitaTitleId(candidate)) titleId=candidate;
  else if(pathAtOrBelow(candidate,APP_DIR)){
    const std::string root=normalizeLocationPath(APP_DIR);
    std::string relative=candidate.substr(std::min(candidate.size(),root.size()));
    while(!relative.empty()&&relative.front()=='/') relative.erase(relative.begin());
    const size_t slash=relative.find('/');
    titleId=relative.substr(0,slash);
  }
  if(!safeVitaTitleId(titleId)) return {};
  const std::string sfo=std::string(APP_DIR)+"/"+titleId+"/sce_sys/param.sfo";
  struct stat info{};
  return stat(sfo.c_str(),&info)==0&&S_ISREG(info.st_mode)?titleId:std::string{};
}
static bool validEntryName(const std::string &name){
  if(name.empty()||name=="."||name==".."||name.size()>255)return false;
  for(unsigned char c:name)if(c<' '||c=='/'||c=='\\'||c==':')return false;
  return true;
}

static void replaceFavoritePathPrefix(const std::string &oldPath,const std::string &newPath){
  const std::string normalizedOld=normalizeLocationPath(oldPath),normalizedNew=normalizeLocationPath(newPath);
  const std::string oldIdentity=pathIdentity(normalizedOld);auto favorites=loadFavoriteFolders();
  for(std::string &path:favorites){
    const std::string normalizedPath=normalizeLocationPath(path),identity=pathIdentity(normalizedPath);
    if(identity==oldIdentity)path=normalizedNew;
    else if(identity.size()>oldIdentity.size()&&identity.compare(0,oldIdentity.size(),oldIdentity)==0&&identity[oldIdentity.size()]=='/')
      path=normalizeLocationPath(normalizedNew+normalizedPath.substr(normalizedOld.size()));
  }
  saveFavoriteFolders(favorites);
  if(!g_fileClipboard.path.empty()&&pathAtOrBelow(g_fileClipboard.path,normalizedOld)){
    const std::string clipboard=normalizeLocationPath(g_fileClipboard.path);
    g_fileClipboard.path=normalizeLocationPath(normalizedNew+clipboard.substr(normalizedOld.size()));
  }
}

static void removeFavoritePathsBelow(const std::string &root){
  auto favorites=loadFavoriteFolders();
  favorites.erase(std::remove_if(favorites.begin(),favorites.end(),[&](const std::string &path){return pathAtOrBelow(path,root);}),favorites.end());
  saveFavoriteFolders(favorites);
  if(!g_fileClipboard.path.empty()&&pathAtOrBelow(g_fileClipboard.path,root))g_fileClipboard={};
}

static void executePaste(const std::string &folder) {
  const std::string source=g_fileClipboard.path;
  const bool move=g_fileClipboard.move;
  struct stat sourceInfo{},destinationInfo{};
  if(lstat(source.c_str(),&sourceInfo)!=0){
    modalMessageStatic("Paste failed",{"The copied item is no longer available."});
    g_fileClipboard={};
    return;
  }
  const std::string destination=joinPath(folder,fileNameOf(source));
  if(pathIdentity(destination)==pathIdentity(source)||(S_ISDIR(sourceInfo.st_mode)&&pathAtOrBelow(destination,source))){
    modalMessageStatic("Paste failed",{"The destination cannot be inside the source."});
    return;
  }
  if(lstat(destination.c_str(),&destinationInfo)==0){
    if(S_ISDIR(sourceInfo.st_mode)){
      modalMessage("Folder already exists",
                   {uiText("Choose another destination or rename the folder first."),destination});
      return;
    }
    if(!S_ISREG(destinationInfo.st_mode)){
      modalMessageStatic("Paste failed",{"The destination is not a regular file."});
      return;
    }
    if(!confirmBox("Replace existing file?",
                   {fileNameOf(destination),"",uiText("The existing file will be replaced.")},"Replace")) return;
  }
  if(move&&deviceOf(source)==deviceOf(destination)&&RenameOver(source,destination)){
    g_rescanAfterSettings=true;
    replaceFavoritePathPrefix(source,destination);
    g_fileClipboard={};
    toastStatic("Move complete");
    return;
  }

  FileCopy copy;
  bool copied=false,moved=false;
  runTransfer(copy,uiText("File transfer"),[&]{
    copied=copy.Run(source,destination);
    moved=copied&&move&&RemoveTree(source);
  });
  if(!copied){
    const std::string error=copy.Error();
    if(error.empty()) toastStatic("Transfer cancelled");
    else modalMessage("Transfer failed",{uiText(error.c_str())});
    return;
  }
  g_rescanAfterSettings=true;
  if(moved) replaceFavoritePathPrefix(source,destination);
  if(move) g_fileClipboard={};
  if(move&&!moved) modalMessageStatic("Move incomplete",{"The copy completed, but the original could not be removed completely.",
                                                        "Review both locations before trying again."});
  else toastStatic("Transfer complete");
}

static std::string nextSmbId(){
  std::unordered_set<std::string> used;
  for(const auto &share:loadSmbSharesFromStore())used.insert(foldedKey(share.id));
  for(int index=1;index<=99;index++){
    const std::string id="share"+std::to_string(index);
    if(!used.count(id))return id;
  }
  return {};
}

static bool editSmbShare(Vita3KLauncher::Storage::SmbShare &share,bool creating) {
  const SettingsPage open;
  Vita3KLauncher::Storage::SmbShare edited=share;
  if(creating) edited.id=nextSmbId();
  constexpr int fieldCount=7,saveRow=7,totalRows=8;
  int sel=0;
  bool done=false,saved=false;
  beginScreenFx();

  auto cleanServer=[&](){
    edited.server=trim(edited.server);
    if(edited.server.rfind("smb://",0)==0) edited.server.erase(0,6);
    while(!edited.server.empty()&&edited.server.back()=='/') edited.server.pop_back();
  };
  auto cleanShare=[&](){
    std::string combined=trim(edited.share);
    if(!edited.path.empty()) combined+="/"+edited.path;
    std::replace(combined.begin(),combined.end(),'\\','/');
    while(!combined.empty()&&combined.front()=='/') combined.erase(combined.begin());
    while(!combined.empty()&&combined.back()=='/') combined.pop_back();
    std::string normalized; bool slash=false;
    for(char value:combined){
      if(value=='/'){ if(slash) continue; slash=true; }
      else slash=false;
      normalized+=value;
    }
    size_t separator=normalized.find('/');
    edited.share=trim(normalized.substr(0,separator));
    edited.path=separator==std::string::npos?std::string{}:trim(normalized.substr(separator+1));
  };
  auto sharedFolder=[&](){ return edited.path.empty()?edited.share:edited.share+"/"+edited.path; };
  auto validate=[&](){
    if(edited.id.empty()){ modalMessageStatic("SMB limit reached",{"No free SMB device identifier is available."}); return false; }
    edited.name=trim(edited.name); cleanServer(); cleanShare();
    if(edited.name.empty()){ modalMessageStatic("Display name required",{"Enter a name used to identify this share in Vita3K."}); return false; }
    if(edited.server.empty()||edited.server.find('/')!=std::string::npos||edited.server.find('\\')!=std::string::npos){
      modalMessageStatic("Invalid SMB server",{"Enter only a host name or IP address.","Example: 192.168.1.20"}); return false;
    }
    bool invalidPath=edited.share.empty()||edited.share.find(':')!=std::string::npos;
    size_t start=0;
    while(!invalidPath&&start<=edited.path.size()){
      size_t slash=edited.path.find('/',start);
      std::string component=trim(edited.path.substr(start,slash==std::string::npos?std::string::npos:slash-start));
      if((component.empty()&&!edited.path.empty())||component=="."||component==".."||component.find(':')!=std::string::npos) invalidPath=true;
      if(slash==std::string::npos) break;
      start=slash+1;
    }
    if(invalidPath){
      modalMessageStatic("Invalid SMB share",{"Enter a share name, optionally followed by folders.","Do not include a drive letter or smb:// prefix."}); return false;
    }
    return true;
  };
  auto editField=[&](int index){
    char value[256]; bool accepted=false;
    if(index==0) accepted=promptTextAdvanced("SMB display name",edited.name.c_str(),value,sizeof(value),false,false,
      "Friendly name shown in the Vita3K file browser.","Example: Living room NAS");
    else if(index==1) accepted=promptTextAdvanced("Server or IP address",edited.server.c_str(),value,sizeof(value),false,false,
      "Enter the network host only. Do not include smb:// or a folder.","Example: 192.168.1.20 or NAS.local");
    else if(index==2){ std::string folder=sharedFolder(); accepted=promptTextAdvanced("Shared folder",folder.c_str(),value,sizeof(value),false,false,
      "Enter the share and an optional folder path inside it.","Nested folders are supported."); }
    else if(index==3) accepted=promptTextAdvanced("Username",edited.user.c_str(),value,sizeof(value),false,true,
      "Account used by the SMB server. Leave blank for guest access.","Leave blank for guest");
    else if(index==4) accepted=promptTextAdvanced("Password",edited.password.c_str(),value,sizeof(value),true,true,
      "Password for the SMB account. It is stored in launcher.ini.","Leave blank when no password is required");
    else if(index==5) accepted=promptTextAdvanced("Workgroup",edited.domain.c_str(),value,sizeof(value),false,true,
      "Usually optional on a home network.","Example: WORKGROUP, or leave blank");
    if(!accepted) return;
    if(index==0) edited.name=value;
    else if(index==1){ edited.server=value; cleanServer(); }
    else if(index==2){ edited.share=value; edited.path.clear(); cleanShare(); }
    else if(index==3) edited.user=value;
    else if(index==4) edited.password=value;
    else if(index==5) edited.domain=value;
    beginScreenFx();
  };
  auto activate=[&](){
    if(sel<6) editField(sel);
    else if(sel==6) edited.auto_mount=!edited.auto_mount;
    else if(validate()){
      share=std::move(edited); saved=true; done=true;
    }
  };

  static const char *labels[totalRows]={"Display name","Server / IP address","Shared folder","Username","Password",
                                        "Workgroup","Connect at startup",""};
  const auto row=[&](int index){
    const std::string values[fieldCount-1]={
      edited.name.empty()?uiText("Not set"):edited.name,
      edited.server.empty()?uiText("Not set"):edited.server,
      edited.share.empty()?uiText("Not set"):sharedFolder(),
      edited.user.empty()?uiText("Guest"):edited.user,
      edited.password.empty()?uiText("Not set"):std::string(std::min<size_t>(16,edited.password.size()),'*'),
      edited.domain.empty()?uiText("Optional"):edited.domain
    };
    ui::Row item;
    item.label=tr(index==saveRow?(creating?"Connect and save":"Save changes"):labels[index]);
    if(index==saveRow) item.icon=ui::Icon::Check;
    else if(index==fieldCount-1){ item.kind=ui::Row::Toggle; item.on=edited.auto_mount; }
    else { item.kind=ui::Row::Opens; item.value=values[index]; }
    return item;
  };
  ui::List list;
  const PageScope page([&]{
    const SDL_FRect panel=drawPageFrame(uiText(creating?"Add SMB network share":"Edit SMB network share"),edited.name);
    list.Layout(panel,totalRows,{{0,""},{saveRow,""}});
    drawRows(list,sel,row);
    static const char *help[totalRows]={
      "A friendly name shown only in Vita3K.","The host name or IP of your SMB server.","The share name and optional folder path.",
      "Leave blank when the share allows guests.","The password for the selected account.","Usually optional on home networks.",
      "Reconnect this share when the launcher opens.","Validate the fields and connect to the share."
    };
    const SDL_FRect &rows=list.PanelRect();
    ui::Line({rows.x+30,rows.y+rows.h+14,rows.w-60,30},tr(help[sel]),18,ui::SOFT);
    const std::string address="smb://"+(edited.server.empty()?std::string("server"):edited.server)+"/"+
                              (edited.share.empty()?std::string("share"):sharedFolder());
    ui::Line({rows.x+30,rows.y+rows.h+44,rows.w-60,30},address,18,ui::BLUE,-1,true);
  });
  while(!done){
    if(!beginUiFrame()||railLeaving()) break;
    SDL_Event event; navRepeat();
    while(!done&&pollUiEvent(event)){
      const RowInput input=rowInput(event,list,totalRows,sel,row);
      if(input.kind==RowInput::Back) done=true;
      else if(input.kind==RowInput::Choose) activate();
    }
    g_page();
    drawPageHints({{"A",sel==saveRow?"Save":sel==fieldCount-1?"Change":"Edit"},{"B","Cancel"}});
    drawFadeIn(); presentUi(); waitForNextFrame();
  }
  return saved;
}

static const char *smbStateText(const Vita3KLauncher::Storage::SmbShare &share){
  using Vita3KLauncher::Storage::SmbConnectionState;
  switch(Vita3KLauncher::Storage::GetSmbConnectionState(share.id)){
    case SmbConnectionState::Connected:return "Connected";
    case SmbConnectionState::Connecting:return "Connecting";
    case SmbConnectionState::Reconnecting:return "Reconnecting";
    case SmbConnectionState::Failed:return "Connection failed";
    default:return share.auto_mount?"Disconnected - auto":"Disconnected";
  }
}

static void networkSharesScreen(){
  using namespace Vita3KLauncher::Storage;
  int sel=0;
  const SettingsPage open;
  auto shares=loadSmbSharesFromStore();
  const auto row=[&](int index){
    ui::Row item;
    if(index==0){ item.label=uiText("Add SMB share"); item.icon=ui::Icon::Plus; return item; }
    const SmbShare &share=shares[index-1];
    item.label=share.name+"  -  smb://"+share.server+"/"+share.share+(share.path.empty()?std::string{}:"/"+share.path);
    item.icon=ui::Icon::Network;
    item.kind=ui::Row::Opens;
    item.value=uiText(smbStateText(share));
    if(GetSmbConnectionState(share.id)==SmbConnectionState::Connected) item.valueColor=ui::GOOD;
    return item;
  };
  ui::List list;
  const PageScope page([&]{
    const std::string summary=std::to_string(shares.size())+" "+uiText(shares.size()==1?"saved share":"saved shares");
    list.Layout(drawPageFrame(uiText("SMB network shares"),{},g_launcherPortrait?std::string{}:summary),
                1+(int)shares.size(),{{0,""},{1,""}},g_rail!=nullptr);
    drawRows(list,sel,row);
  });
  beginScreenFx();
  for(;;){
    if(!beginUiFrame()||railLeaving())return;
    bool rebuild=false;
    SDL_Event event;navRepeat();
    while(!rebuild&&pollUiEvent(event)){
      const RowInput input=rowInput(event,list,1+(int)shares.size(),sel,row);
      if(input.kind==RowInput::Back)return;
      if(input.kind!=RowInput::Choose)continue;
      if(sel==0){
        if(shares.size()>=8){toastStatic("Maximum of 8 SMB shares");continue;}
        SmbShare share;
        if(editSmbShare(share,true)){
          shares.push_back(share);saveSmbShares(shares);
          mountSmbWithUi(share);
          sel=(int)shares.size();rebuild=true;
        }
        continue;
      }
      SmbShare &share=shares[sel-1];
      const bool mounted=IsSmbMounted(share.id);
      const char *actions[]={mounted?"Disconnect":"Connect","Edit","Toggle connect at startup","Remove"};
      const int action=dropdown(list.RowRect(sel),actions,4,-1,true);
      if(action==0){
        std::string error;
        if(!mounted)mountSmbWithUi(share);
        else if(!UnmountSmb(share.id,&error))modalMessage("SMB disconnect failed",{uiText(error.c_str())});
        rebuild=true;
      } else if(action==1){
        SmbShare edited=share;
        if(editSmbShare(edited,false)){
          std::string error;
          if(!UnmountSmb(share.id,&error)){modalMessage("SMB disconnect failed",{uiText(error.c_str())});continue;}
          share=std::move(edited);saveSmbShares(shares);
          if(mounted||share.auto_mount)mountSmbWithUi(share);
          rebuild=true;
        }
      } else if(action==2){share.auto_mount=!share.auto_mount;saveSmbShares(shares);rebuild=true;}
      else if(action==3&&confirmBox("Remove SMB share?",{share.name,"",uiText("No files on the server will be deleted.")},"Remove")){
        std::string error;
        if(!UnmountSmb(share.id,&error)){modalMessage("SMB disconnect failed",{uiText(error.c_str())});continue;}
        const std::string root=SmbRootPath(share.id);shares.erase(shares.begin()+sel-1);saveSmbShares(shares);
        removeFavoritePathsBelow(root);sel=std::max(0,sel-1);rebuild=true;
      }
    }
    if(rebuild){ shares=loadSmbSharesFromStore(); sel=std::clamp(sel,0,(int)shares.size()); }
    g_page();
    drawPageHints({{"A","Select"},{"B","Back"}});
    drawFadeIn();presentUi();waitForNextFrame();
  }
}

static bool ensurePathMounted(const std::string &path){
  for(const auto &share:loadSmbSharesFromStore()){
    const std::string root=Vita3KLauncher::Storage::SmbRootPath(share.id);
    if(pathAtOrBelow(path,root)){
      return Vita3KLauncher::Storage::IsSmbMounted(share.id)||mountSmbWithUi(share);
    }
  }
  return true;
}

static bool isUsbStoragePath(const std::string &path){
  const size_t colon=path.find(':');
  if(colon<4||tolower((unsigned char)path[0])!='u'||tolower((unsigned char)path[1])!='m'||tolower((unsigned char)path[2])!='s')return false;
  for(size_t index=3;index<colon;index++)if(!isdigit((unsigned char)path[index]))return false;
  return true;
}

enum class BrowserItemKind{Up,Paste,Favorite,Directory,File,Location,Smb,ManageSmb};
struct BrowserItem{
  std::string label,path;
  BrowserItemKind kind=BrowserItemKind::File;
  bool directory=false;
  std::string value;
  std::string storageId;
  BrowserItem()=default;
  BrowserItem(std::string itemLabel,std::string itemPath,BrowserItemKind itemKind,
              bool isDirectory,std::string itemValue={},std::string id={})
    :label(std::move(itemLabel)),path(std::move(itemPath)),kind(itemKind),
     directory(isDirectory),value(std::move(itemValue)),storageId(std::move(id)){}
};

static std::vector<BrowserItem> browserItems(const std::string &current,bool &opened,bool imageOnly=false){
  std::vector<BrowserItem> items;opened=true;
  if(current.empty()){
    items.push_back({uiText("SD card"),"sdmc:/",BrowserItemKind::Location,true});
    for(const auto &usb:Vita3KLauncher::Storage::ListUsbLocations())
      items.push_back({usb.label,usb.path,BrowserItemKind::Location,true,"USB",usb.id});
    for(const auto &share:loadSmbSharesFromStore()){
      const bool mounted=Vita3KLauncher::Storage::IsSmbMounted(share.id);
      items.push_back({share.name.empty()?share.share:share.name,Vita3KLauncher::Storage::SmbBrowsePath(share),
                       BrowserItemKind::Smb,true,uiText(mounted?"Connected":"Disconnected")});
    }
    for(const auto &favorite:loadFavoriteFolders())
      items.push_back({favorite,favorite,BrowserItemKind::Location,true,uiText("Pinned")});
    items.push_back({uiText("SMB network shares"),"",BrowserItemKind::ManageSmb,true});
    return items;
  }
  if(!imageOnly&&!g_fileClipboard.path.empty())
    items.push_back({uiText("Paste here"),current,BrowserItemKind::Paste,true,
                     uiText(g_fileClipboard.move?"Move":"Copy")+" "+fileNameOf(g_fileClipboard.path)});
  if(!imageOnly){
    auto favorites=loadFavoriteFolders();
    const bool pinned=std::any_of(favorites.begin(),favorites.end(),[&](const std::string &path){return pathIdentity(path)==pathIdentity(current);});
    items.push_back({uiText(pinned?"Unpin folder":"Pin folder"),current,BrowserItemKind::Favorite,true});
  }
  items.push_back({uiText("Parent folder"),parentFolder(current),BrowserItemKind::Up,true});
  std::vector<FolderEntry> listed;
  if(!ListFolder(current,listed)&&listed.empty()){opened=false;return items;}
  std::vector<BrowserItem> entries;
  for(const FolderEntry &entry:listed){
    if(!entry.folder&&!entry.file)continue;
    const std::string path=joinPath(current,entry.name);
    if(imageOnly&&!entry.folder){
      const size_t dot=path.find_last_of('.');std::string extension=dot==std::string::npos?std::string{}:path.substr(dot);
      std::transform(extension.begin(),extension.end(),extension.begin(),[](unsigned char value){return (char)std::tolower(value);});
      if(extension!=".png"&&extension!=".jpg"&&extension!=".jpeg"&&extension!=".webp"&&extension!=".bmp")continue;
    }
    entries.push_back({entry.name+(entry.folder?"/":""),path,
      entry.folder?BrowserItemKind::Directory:BrowserItemKind::File,entry.folder,
      entry.folder?std::string{}:humanBytes(entry.size)});
  }
  std::sort(entries.begin(),entries.end(),[](const BrowserItem &left,const BrowserItem &right){
    if(left.directory!=right.directory)return left.directory>right.directory;
    return strcasecmp(left.label.c_str(),right.label.c_str())<0;
  });
  items.insert(items.end(),std::make_move_iterator(entries.begin()),std::make_move_iterator(entries.end()));
  return items;
}

static ui::Icon browserIcon(const BrowserItem &item){
  switch(item.kind){
    case BrowserItemKind::Up:return ui::Icon::Back;
    case BrowserItemKind::Paste:return ui::Icon::File;
    case BrowserItemKind::Favorite:return ui::Icon::Star;
    case BrowserItemKind::Directory:return ui::Icon::Folder;
    case BrowserItemKind::Smb:case BrowserItemKind::ManageSmb:return ui::Icon::Network;
    case BrowserItemKind::Location:
      return !item.storageId.empty()?ui::Icon::Usb:filesystemRoot(item.path)?ui::Icon::Card:ui::Icon::Star;
    case BrowserItemKind::File:break;
  }
  return ui::Icon::File;
}
static bool toggleFavorite(const std::string &path){
  auto favorites=loadFavoriteFolders();const std::string identity=pathIdentity(path);
  auto found=std::find_if(favorites.begin(),favorites.end(),[&](const std::string &entry){return pathIdentity(entry)==identity;});
  const bool pin=found==favorites.end();
  if(pin){
    if(favorites.size()>=24){toastStatic("Maximum of 24 pinned folders");return false;}
    favorites.push_back(normalizeLocationPath(path));
  } else favorites.erase(found);
  saveFavoriteFolders(favorites);toastStatic(pin?"Folder pinned":"Folder unpinned");return true;
}

static bool installBrowserFile(const BrowserItem &item){
  const auto type=importType(item.path);
  return type&&installFile({item.path,fileNameOf(item.path),*type});
}

static bool browserFolderIsVitaContent(const std::string &path){
  struct stat info{};
  if(stat((path+"/sce_sys/param.sfo").c_str(),&info)==0&&S_ISREG(info.st_mode))return true;
  const std::string name=fileNameOf(path);
  for(const char *container:{"app","patch","addcont","reAddcont"}){
    if(name==container)return true;
    if(stat((path+"/"+container).c_str(),&info)==0&&S_ISDIR(info.st_mode))return true;
  }
  return false;
}

static bool browserActions(const BrowserItem &item,const SDL_FRect &row){
  if(item.kind!=BrowserItemKind::Directory&&item.kind!=BrowserItemKind::File)return false;
  enum Action{Install,Copy,Move,Rename,Pin};
  std::vector<Action> actions;std::vector<std::string> labels;
  if(item.kind==BrowserItemKind::File){
    if(const auto type=importType(item.path)){
      actions.push_back(Install);
      labels.push_back(*type==ImportType::Package?"Install Vita package":*type==ImportType::Firmware?"Use as Vita firmware":
        *type==ImportType::License?"Install Vita license":
        fileExtension(item.path)==".vpk"?"Install Vita app (VPK)":"Install Vita archive");
    }
  } else if(item.path.rfind("sdmc:/",0)==0&&browserFolderIsVitaContent(item.path)){   // (the installer only has the SD card)
    actions.push_back(Install);labels.push_back("Install Vita content (folder)");
  }
  actions.push_back(Copy);labels.push_back("Copy");
  actions.push_back(Move);labels.push_back("Move");
  actions.push_back(Rename);labels.push_back("Rename");
  if(item.directory){
    auto favorites=loadFavoriteFolders();
    const bool pinned=std::any_of(favorites.begin(),favorites.end(),[&](const std::string &path){return pathIdentity(path)==pathIdentity(item.path);});
    actions.push_back(Pin);labels.push_back(pinned?"Unpin folder":"Pin folder");
  }
  std::vector<const char*> choices;for(const auto &label:labels)choices.push_back(label.c_str());
  const int selected=dropdown(row,choices.data(),(int)choices.size(),-1,true);
  if(selected<0||selected>=(int)actions.size())return false;
  switch(actions[selected]){
    case Install:return item.kind==BrowserItemKind::Directory?requestInstall(item.path):installBrowserFile(item);
    case Copy:g_fileClipboard={item.path,false};toastStatic("Copied to clipboard");return false;
    case Move:g_fileClipboard={item.path,true};toastStatic("Move queued");return false;
    case Rename:{
      char name[256];const std::string oldName=fileNameOf(item.path);
      if(!promptText("Rename",oldName.c_str(),name,sizeof(name)))return false;
      const std::string newName=trim(name);
      if(!validEntryName(newName)){modalMessageStatic("Invalid name",{"Names cannot contain /, \\, :, or control characters."});return false;}
      const std::string destination=joinPath(parentFolder(item.path),newName);struct stat destinationInfo{};
      if(lstat(destination.c_str(),&destinationInfo)==0){modalMessageStatic("Rename failed",{"An item with that name already exists."});return false;}
      if(rename(item.path.c_str(),destination.c_str())!=0){modalMessage("Rename failed",{strerror(errno)});return false;}
      replaceFavoritePathPrefix(item.path,destination);g_rescanAfterSettings=true;toastStatic("Renamed");return true;
    }
    case Pin:return toggleFavorite(item.path);
  }
  return false;
}

static bool runFileBrowser(std::string *selectedImage=nullptr,const std::string &start={}){
  const bool imageMode=selectedImage!=nullptr;
  std::string current=normalizeLocationPath(start);if(!current.empty()&&!ensurePathMounted(current))current.clear();
  int sel=0;
  std::vector<BrowserItem> items;
  const SettingsPage open;
  const auto row=[&](int index){
    const BrowserItem &item=items[index];
    ui::Row result;
    result.label=item.label;
    result.value=item.value;
    result.icon=browserIcon(item);
    if(item.kind==BrowserItemKind::Directory||item.kind==BrowserItemKind::Location||
       item.kind==BrowserItemKind::Smb||item.kind==BrowserItemKind::ManageSmb) result.kind=ui::Row::Opens;
    return result;
  };
  ui::List list;
  const PageScope page([&]{
    const SDL_FRect panel=drawPageFrame(uiText(imageMode?"Select local cover":"File manager"),{},current.empty()?uiText("Locations"):current);
    const auto entry=std::find_if(items.begin(),items.end(),[](const BrowserItem &item){
      return item.kind==BrowserItemKind::Directory||item.kind==BrowserItemKind::File;});
    std::vector<ui::List::Group> groups{{0,""}};
    if(!current.empty()&&entry!=items.end()&&entry!=items.begin())groups.push_back({(int)(entry-items.begin()),""});
    list.Layout(panel,(int)items.size(),groups,true);
    drawRows(list,sel,row);
  });
  std::string left;   // the folder that was open before its parent
  const auto enter=[&](const std::string &path){current=path;sel=0;};
  const auto leave=[&](const std::string &parent){left=current;enter(parent);};
  std::uint64_t usbGeneration=Vita3KLauncher::Storage::UsbStatusGeneration();
  beginScreenFx();
  for(;;){
    bool opened=false;
    // (the network can take a while)
    if(deviceOf(current).rfind("v3ksmb_",0)==0)
      runBusyTask("Reading network folder",current,[&]{items=browserItems(current,opened,imageMode);});
    else items=browserItems(current,opened,imageMode);
    if(!opened){modalMessage("Folder unavailable",{current,"",uiText("The device may be disconnected.")});enter({});continue;}
    const int count=(int)items.size();
    if(!count){current.clear();continue;}
    if(!left.empty())for(int index=0;index<count;index++)
      if(items[index].kind!=BrowserItemKind::Up&&pathIdentity(items[index].path)==pathIdentity(left))sel=index;
    left.clear();
    sel=std::clamp(sel,0,count-1);
    list.Reset();
    bool rebuild=false;
    while(!rebuild){
      if(!beginUiFrame())return false;
      if(railLeaving())return g_pendingInstall;
      const std::uint64_t generation=Vita3KLauncher::Storage::UsbStatusGeneration();
      if(generation!=usbGeneration){
        usbGeneration=generation;
        if(!current.empty()&&isUsbStoragePath(current)){
          struct stat info{};
          if(stat(current.c_str(),&info)!=0){modalMessageStatic("USB storage removed",{"The current USB device was disconnected."});enter({});rebuild=true;continue;}
        } else if(current.empty()){rebuild=true;continue;}
      }
      SDL_Event event;navRepeat();
      while(!rebuild&&pollUiEvent(event)){
        const RowInput input=rowInput(event,list,count,sel,row);
        if(railLeaving())return g_pendingInstall;
        const BrowserItem item=items[sel];
        if(input.kind==RowInput::Back){
          if(current.empty())return g_pendingInstall;
          leave(parentFolder(current));rebuild=true;
        } else if(input.kind==RowInput::Button){
          if(Vita3KLauncher::Storage::CanEjectUsb&&input.value==SDL_CONTROLLER_BUTTON_START&&current.empty()&&!item.storageId.empty()){
            if(confirmBox("Safely eject USB?",{item.label,uiText("Close files using this drive before ejecting.")})){
              std::string error;
              if(Vita3KLauncher::Storage::SafelyEjectUsb(item.storageId,&error)){
                toastStatic("USB drive can now be removed");rebuild=true;
              } else modalMessage("USB eject failed",{uiText(error.c_str())});
            }
          } else if(input.value==BTN_X&&!imageMode){
            if(browserActions(item,list.RowRect(sel)))rebuild=true;
            if(g_pendingInstall)return true;
          } else if(input.value==BTN_Y&&!imageMode&&!current.empty()&&!g_fileClipboard.path.empty()){executePaste(current);rebuild=true;}
        } else if(input.kind==RowInput::Choose){
          switch(item.kind){
            case BrowserItemKind::Paste:executePaste(current);rebuild=true;break;
            case BrowserItemKind::Favorite:toggleFavorite(current);rebuild=true;break;
            case BrowserItemKind::Up:leave(item.path);rebuild=true;break;
            case BrowserItemKind::Directory:enter(item.path);rebuild=true;break;
            case BrowserItemKind::ManageSmb:networkSharesScreen();rebuild=true;break;
            case BrowserItemKind::Location:case BrowserItemKind::Smb:
              if(ensurePathMounted(item.path)){enter(item.path);rebuild=true;}
              break;
            case BrowserItemKind::File:
              if(imageMode){*selectedImage=item.path;return false;}
              if(browserActions(item,list.RowRect(sel)))rebuild=true;
              if(g_pendingInstall)return true;
              break;
          }
        }
      }
      if(rebuild)break;
      g_page();
      const BrowserItem &item=items[sel];
      const bool entry=item.kind==BrowserItemKind::File||item.kind==BrowserItemKind::Directory;
      std::vector<FootItem> hints{{"A","Select"}};
      if(!imageMode&&entry)hints.push_back({"X","Actions"});
      if(!imageMode&&!current.empty()&&!g_fileClipboard.path.empty())hints.push_back({"Y","Paste"});
      if(Vita3KLauncher::Storage::CanEjectUsb&&current.empty()&&!item.storageId.empty())hints.push_back({"+","Safely eject"});
      hints.push_back({"B","Back"});
      drawPageHints(hints);
      drawFadeIn();presentUi();waitForNextFrame();
    }
  }
}

static bool runFileManager(){return runFileBrowser();}

static std::string browseCoverImage(const std::string &start){
  std::string selected;runFileBrowser(&selected,start);return selected;
}

// A tap on the Check for Updates button arrives as this made-up controller button.
static constexpr int UPDATE_BUTTON_TAP=SDL_CONTROLLER_BUTTON_MAX;

static void launcherSettingsScreen() {
  static int sel=0;
  const int optionCount=(int)(sizeof(S_launcher)/sizeof(Opt));
  // Check for Updates is a button below the rows.
  const int updateRow=optionCount,count=optionCount+1;
  auto applyChange=[&](){
    const std::string previousLanguage(LauncherLocalization::CurrentLanguage());
    LauncherLocalization::SetLanguage(storeGet(g_global,"Wrapper/Language","system"));
    if(previousLanguage!=LauncherLocalization::CurrentLanguage()&&!loadUiFonts())
      toastStatic("Could not load the system font.");
    const int previousRotation=g_launcherRotation,requested=atoi(storeGet(g_global,"Wrapper/LauncherRotation","0"));
    applyLauncherAppearance();
    if(g_launcherRotation!=requested) toastStatic("Could not change launcher orientation");
    if(g_launcherRotation!=previousRotation){
      g_touch={};
      beginScreenFx();
    }
    uiAudioSetEnabled(strcmp(storeGet(g_global,"Wrapper/UiSounds","true"),"false")!=0);
  };
  const SettingsPage open;
  ui::List list;
  const auto row=[&](int index){
    if(index<optionCount) return optionRow(S_launcher[index]);
    ui::Row item; item.label=tr("Check for Updates"); item.value=launcherUpdateStatusText(); item.kind=ui::Row::Opens;
    return item;
  };
  SDL_FRect button{};
  const PageScope page([&]{
    const SDL_FRect panel=drawPageFrame(uiText("Launcher"));
    constexpr float buttonHeight=58,statusHeight=34;
    list.Layout({panel.x,panel.y,panel.w,panel.h-buttonHeight-statusHeight-20},optionCount);
    drawRows(list,sel,row);
    const SDL_FRect &rows=list.PanelRect();
    const float width=std::min(500.f,panel.w-40);
    button={panel.x+(panel.w-width)/2,rows.y+rows.h+20,width,buttonHeight};
    const bool selected=sel==updateRow&&!(g_rail&&g_rail->focused);
    ui::Round(button,14,ui::TILE);
    ui::Button(button,tr("Check for Updates"),selected);
    ui::Line({panel.x,button.y+buttonHeight+6,panel.w,statusHeight-6},launcherUpdateStatusText(),17,selected?ui::INK:ui::SOFT,0);
  });
  for(;;){
    if(!beginUiFrame()||railLeaving()) break;
    SDL_Event event; navRepeat();
    bool done=false;
    while(!done&&pollUiEvent(event)){
      const RowInput input=rowInput(event,list,count,sel,row);
      const bool onOption=sel<optionCount;
      if(input.kind==RowInput::Back) done=true;
      else if(input.kind==RowInput::Button&&input.value==UPDATE_BUTTON_TAP){
        sel=updateRow;
        uiAudioPlay(UiSound::Confirm);
        runUpdateScreen();
        done=g_updateInstallExitRequested||railLeaving();
      }
      else if(input.kind==RowInput::Step&&onOption){ optAdjust(S_launcher[sel],input.value); applyChange(); }
      else if(input.kind==RowInput::Choose&&!onOption){
        runUpdateScreen();
        done=g_updateInstallExitRequested||railLeaving();
      } else if(input.kind==RowInput::Choose){
        const Opt &option=S_launcher[sel];
        if(option.type==OT_TEXT){
          char value[1024];
          if(promptTextAdvanced(option.label,iniGet(option.key,option.def),value,sizeof(value),false,true))
            iniSet(option.key,value);
        } else optActivate(option,list.RowRect(sel));
        applyChange();
      } else if(input.kind==RowInput::Button&&input.value==BTN_X){
        if(onOption) showOptionHelp("Launcher",S_launcher[sel],"Launcher setting");
        else showHelpCard("Launcher","Check for Updates","Launcher updates",
          "Checks the Vita3K-nx releases on GitHub, shows their notes, and replaces this launcher once the download is verified.",nullptr,"Launcher action");
      } else if(input.kind==RowInput::Button&&input.value==BTN_Y&&onOption&&resetOption(S_launcher[sel])){
        applyChange();
        toastStatic("Setting reset to default");
      }
    }
    if(done) break;
    g_page();
    if(sel<optionCount) drawPageHints(optionHints(S_launcher[sel]));
    else drawPageHints({{"A","Open"},{"X","Info"},{"B","Back"}});
    g_footHits.push_back({button,UPDATE_BUTTON_TAP});
    drawFadeIn(); presentUi(); waitForNextFrame();
  }
  storeSave(g_global,LAUNCHER_INI);
}

static void homebrewModulesScreen(){
  static int sel=0;
  const int rowCount=modules_count();
  modules_refresh();

  auto installRow=[&](){
    const ModuleEntry &entry=modules_entry(sel);
    std::string error;
    int result=MODULE_CANCELLED;
    runCancellableTask("Contacting GitHub",entry.repo,[&](const std::atomic_bool &cancel){ result=modules_install(sel,&cancel,error); });
    modules_refresh();
    if(result==MODULE_CANCELLED) return;
    if(result==MODULE_OK)
      toast((std::string(entry.name)+": "+uiText("Installed")).c_str());
    else if(result==MODULE_UP_TO_DATE)
      toast((std::string(entry.name)+": "+uiText("Up to date")).c_str());
    else
      modalMessage(modules_error_text(result),
        {uiText(error.empty()?"The module could not be installed.":error.c_str())});
  };

  const SettingsPage open;
  const auto row=[&](int index){
    const char *tag=modules_installed_tag(index);
    ui::Row item;
    item.label=modules_entry(index).name;
    item.icon=ui::Icon::Wrench;
    item.value=uiText(modules_installed(index)?"Installed":"Not installed");
    if(modules_installed(index)){
      if(tag&&*tag) item.value+=std::string(" ")+tag;
      item.valueColor=ui::GOOD;
    }
    return item;
  };
  ui::List list;
  const PageScope page([&]{
    list.Layout(drawPageFrame(uiText("Homebrew modules")),rowCount,{},g_rail!=nullptr);
    drawRows(list,sel,row);
  });
  beginScreenFx();
  for(;;){
    if(!beginUiFrame()||railLeaving())return;
    SDL_Event event;navRepeat();
    while(pollUiEvent(event)){
      const RowInput input=rowInput(event,list,rowCount,sel,row);
      if(input.kind==RowInput::Back)return;
      if(input.kind==RowInput::Choose)installRow();
      else if(input.kind==RowInput::Button&&input.value==BTN_X){
        const ModuleEntry &entry=modules_entry(sel);
        showHelpCard("Homebrew modules",entry.name,"Optional module",entry.description,nullptr,entry.repo);
      }
    }
    g_page();
    drawPageHints({{"A","Install / update"},{"X","Info"},{"B","Back"}});
    drawFadeIn();presentUi();waitForNextFrame();
  }
}

static void libraryStorageScreen(){
  static int sel=0;
  constexpr int rowCount=8;
  static const char *labels[rowCount]={"File manager","PS Vita firmware","SMB network shares","Download covers","Compatibility database","Homebrew modules","Library filters","First steps"};
  // These ask the SD card, so only when the page opens and after something was done.
  bool firmware=false;
  int installedModules=0;
  const auto refresh=[&]{
    firmware=firmware_is_installed();
    modules_refresh();
    installedModules=0;
    for(int i=0;i<modules_count();i++) if(modules_installed(i)) installedModules++;
  };
  refresh();
  const SettingsPage open;
  const auto row=[&](int index){
    static const ui::Icon icons[rowCount]={ui::Icon::File,ui::Icon::System,ui::Icon::Network,ui::Icon::Image,ui::Icon::Check,ui::Icon::Wrench,ui::Icon::Grid,ui::Icon::Star};
    ui::Row item;
    item.label=tr(labels[index]);
    item.icon=icons[index];
    item.kind=ui::Row::Opens;
    switch(index){
      case 0: item.value=tr("SD / USB / SMB"); break;
      case 1:
        item.value=tr(firmware?"Installed":"Not installed");
        if(firmware) item.valueColor=ui::GOOD;
        break;
      case 2: {
        const auto shares=loadSmbSharesFromStore();
        const auto mounted=std::count_if(shares.begin(),shares.end(),[](const auto &share){return Vita3KLauncher::Storage::IsSmbMounted(share.id);});
        item.value=std::to_string(mounted)+" / "+std::to_string(shares.size());
        break;
      }
      case 3: item.value="SteamGridDB"; break;
      case 4: item.value=compatdb_loaded()?std::to_string(compatdb_count())+" "+uiText("titles"):uiText("Not downloaded"); break;
      case 5: item.value=std::to_string(installedModules)+" / "+std::to_string(modules_count()); break;
    }
    return item;
  };
  ui::List list;
  const PageScope page([&]{
    list.Layout(drawPageFrame(uiText("Library & storage")),rowCount,{},g_rail!=nullptr);
    drawRows(list,sel,row);
  });
  auto openRow=[&](){
    if(sel==0)runFileManager();
    else if(sel==1)firmwareSetupFlow();
    else if(sel==2)networkSharesScreen();
    else if(sel==3)downloadAllCovers();
    else if(sel==4)downloadCompatibilityDatabase();
    else if(sel==5)homebrewModulesScreen();
    else if(sel==6)libraryFilterMenu(list.RowRect(sel));
    else setupScreen();
  };
  for(;;){
    if(!beginUiFrame()||railLeaving())return;
    SDL_Event event;navRepeat();
    while(pollUiEvent(event)){
      const RowInput input=rowInput(event,list,rowCount,sel,row);
      if(input.kind==RowInput::Back)return;
      if(input.kind==RowInput::Choose){
        openRow();
        if(g_pendingInstall||railLeaving())return;
        refresh();
      } else if(input.kind==RowInput::Button&&input.value==BTN_X){
        static const char *descriptions[rowCount]={
          "Browse every file and folder on SD, USB, and SMB. Copy, move, rename, pin folders, and install Vita PKGs, licenses, or PUP firmware from a selected file's Actions menu.",
          "Downloads and installs the official PS Vita firmware, or installs it from your own PUP files.",
          "Add, edit, connect, disconnect, and remove reusable SMB network locations for the file manager.",
          "Downloads missing covers and background artwork from SteamGridDB. Existing local artwork is preserved.",
          "Downloads the Vita3K compatibility database, which colours a small dot on each cover with that game's reported playability. The emulator reads the same file.",
          "Installs the optional modules some titles and homebrew ports expect to already be present: the SceShaccCg shader compiler, and the kubridge and FdFix plugins. Each is fetched from its own latest GitHub release.",
          "Search the library or open a collection. Favorites and recently played games have their own library tabs.",
          "What a new installation needs: the firmware, games, and optional downloads."};
        showHelpCard("Library & storage",labels[sel],"Storage category",descriptions[sel],nullptr,"Launcher tools");
      }
    }
    g_page();
    drawPageHints({{"A","Open"},{"X","Info"},{"B","Back"}});
    drawFadeIn();presentUi();waitForNextFrame();
  }
}

static const char *settingsCategoryDescription(int screen){
  switch(screen){
    case SCR_FRAMEGEN:return "Configures LSFG frame generation (requires Lossless.dll in sdmc:/config/lsfg/) and open MAKO Scaler / SMAA post-processing.";
    case SCR_EMULATION:return "Controls Vita module loading and CPU execution.";
    case SCR_GRAPHICS:return "Controls renderer selection, graphics quality, scaling, caches, and performance diagnostics.";
    case SCR_AUDIO:return "Controls Switch audio output, volume, and Vita NGS support.";
    case SCR_SYSTEM:return "Controls Vita language, formats, PS TV behavior, and logging.";
    case SCR_NETWORK:return "Controls Vita network emulation, PSN state, and ad-hoc configuration.";
    case SCR_CONTROLLER:return "Controls Switch buttons, sticks, motion, and touch emulation.";
    case SCR_TOUCH:return "Map buttons to the front and rear touch panels.";
    default:return "Vita3K configuration category.";
  }
}

// Vita users have their own save data and trophies in ux0/user/<ID>. The chosen one goes into config.yml.

struct VitaUser { std::string id, name; };

static std::string userDirectory(const std::string &id){
  return std::string(USER_DIR) + "/" + id;
}

static std::vector<VitaUser> loadVitaUsers(){
  std::vector<VitaUser> users;
  std::vector<FolderEntry> entries;
  ListFolder(USER_DIR,entries);
  for(const FolderEntry &entry:entries){
    if(!entry.folder) continue;
    const std::string &name=entry.name,path=userDirectory(name);
    tinyxml2::XMLDocument doc;
    if(doc.LoadFile((path+"/user.xml").c_str())!=tinyxml2::XML_SUCCESS) continue;
    const tinyxml2::XMLElement *root=doc.FirstChildElement("user");
    if(!root) continue;

    VitaUser user;
    user.id=name;
    const char *label=root->Attribute("name");
    user.name=(label&&*label)?label:user.id;
    users.push_back(std::move(user));
  }
  std::sort(users.begin(),users.end(),[](const VitaUser &a,const VitaUser &b){return a.id<b.id;});
  return users;
}

static std::string nextFreeUserId(const std::vector<VitaUser> &users){
  for(int candidate=0;candidate<100;candidate++){
    char id[4]; snprintf(id,sizeof(id),"%02d",candidate);
    bool taken=false;
    for(const VitaUser &user:users) if(user.id==id){taken=true;break;}
    if(!taken) return id;
  }
  return {};
}

// (the emulator's own data in the file stays)
static bool saveVitaUser(const std::string &id,const std::string &name){
  const std::string path=userDirectory(id);
  if(!ensureDirectory(USER_DIR)||!ensureDirectory(path.c_str())) return false;
  const std::string file=path+"/user.xml";

  tinyxml2::XMLDocument doc;
  tinyxml2::XMLElement *root=nullptr;
  if(doc.LoadFile(file.c_str())==tinyxml2::XML_SUCCESS) root=doc.FirstChildElement("user");
  if(!root){
    doc.Clear();
    doc.InsertFirstChild(doc.NewDeclaration(R"(xml version="1.0" encoding="utf-8")"));
    root=doc.NewElement("user");
    doc.InsertEndChild(root);
    tinyxml2::XMLElement *theme=doc.NewElement("theme");
    theme->SetAttribute("use-background",true);
    tinyxml2::XMLElement *content=doc.NewElement("content-id");
    content->SetText("default");
    theme->InsertEndChild(content);
    root->InsertEndChild(theme);
    tinyxml2::XMLElement *start=doc.NewElement("start-screen");
    start->SetAttribute("type","default");
    start->InsertEndChild(doc.NewElement("path"));
    root->InsertEndChild(start);
    root->InsertEndChild(doc.NewElement("backgrounds"));
  }
  root->SetAttribute("id",id.c_str());
  root->SetAttribute("name",name.c_str());

  const std::string temporary=file+".tmp";
  if(doc.SaveFile(temporary.c_str())!=tinyxml2::XML_SUCCESS){ remove(temporary.c_str()); return false; }
  remove(file.c_str());
  if(rename(temporary.c_str(),file.c_str())!=0){ remove(temporary.c_str()); return false; }
  fsdevCommitDevice("sdmc");
  return true;
}

static std::string currentUserId(){ return storeGet(g_global,"Wrapper/UserId",""); }

static void setCurrentUserId(const std::string &id){
  storeSet(g_global,"Wrapper/UserId",id.c_str());
  storeSave(g_global,LAUNCHER_INI);
}

// SceNpManager rejects names longer than this, which breaks trophy-using titles.
static constexpr size_t kUserNameMax=16;

// Deletes folders on the SD card. True when nothing is left of them.
static bool deleteFolders(const std::string &detail,const std::vector<std::string> &folders){
  bool gone=true;
  runBusyTask("Deleting...",detail,[&]{
    for(const std::string &folder:folders){
      struct stat info{};
      if(stat(folder.c_str(),&info)==0) gone&=R_SUCCEEDED(fsdevDeleteDirectoryRecursively(folder.c_str()));
    }
  });
  if(!gone) modalMessageStatic("Delete failed",{"Some files could not be removed."});
  return gone;
}

// What can be done with a user.
static void userPage(const VitaUser &user){
  static const char *titles[3]={"Use this user","Rename","Delete"};
  static const ui::Icon icons[3]={ui::Icon::Check,ui::Icon::Edit,ui::Icon::Delete};
  int sel=0;
  const SettingsPage open;
  const auto row=[&](int index){
    ui::Row item;
    item.label=tr(titles[index]);
    item.icon=icons[index];
    if(index==0) item.value=tr(user.id==currentUserId()?"Selected":"Not selected");
    if(index==2) item.labelColor=ui::RED;
    return item;
  };
  ui::List list;
  const PageScope page([&]{
    list.Layout(drawPageFrame(user.name),3,{},g_rail!=nullptr);
    drawRows(list,sel,row);
  });
  beginScreenFx();
  for(;;){
    if(!beginUiFrame()||railLeaving()) return;
    SDL_Event event; navRepeat();
    while(pollUiEvent(event)){
      const RowInput input=rowInput(event,list,3,sel,row);
      if(input.kind==RowInput::Back) return;
      if(input.kind==RowInput::Button&&input.value==BTN_X){
        static const char *kinds[3]={"Active profile","Profile name","Profile and its data"};
        static const char *descriptions[3]={
          "Selects this user for the next game launch. Save data and trophies belong to the selected user.",
          "Changes the displayed name. Vita software rejects names longer than 16 characters.",
          "Deletes this user together with all of its save data and trophies. This cannot be undone."};
        showHelpCard("Users",titles[sel],kinds[sel],descriptions[sel],nullptr,"User action");
      }
      if(input.kind!=RowInput::Choose) continue;
      if(sel==0){
        setCurrentUserId(user.id);
        toastStatic("User selected");
      } else if(sel==1){
        char name[kUserNameMax+1];
        if(!promptText("New name",user.name.c_str(),name,sizeof(name))) return;
        toastStatic(saveVitaUser(user.id,name)?"User renamed":"Could not rename the user");
      } else if(confirmBox("Delete this user?",
                 {user.name+" ("+user.id+")","",
                  uiText("All of this user's save data and trophies are deleted."),
                  uiText("Installed games and their files are not touched.")},"Delete")){
        const bool gone=deleteFolders(user.name,{userDirectory(user.id)});
        if(user.id==currentUserId()) setCurrentUserId("");
        if(gone) toastStatic("User deleted");
      } else continue;
      return;
    }
    g_page();
    drawPageHints({{"A","Select"},{"X","Info"},{"B","Back"}});
    drawFadeIn(); presentUi(); waitForNextFrame();
  }
}

static void usersScreen(){
  std::vector<VitaUser> users=loadVitaUsers();
  std::string active=currentUserId();
  if(!active.empty()&&std::none_of(users.begin(),users.end(),
       [&](const VitaUser &user){return user.id==active;})){
    active.clear();
    setCurrentUserId("");
  }

  int sel=0;
  const auto createUser=[&]{
    char name[kUserNameMax+1];
    if(!promptText("Name for the new user","",name,sizeof(name))) return;
    const std::string id=nextFreeUserId(users);
    if(id.empty()){ toastStatic("No free user slot is available"); return; }
    if(!saveVitaUser(id,name)){ toastStatic("Could not create the user"); return; }
    if(active.empty()) setCurrentUserId(id);
    toastStatic("User created");
  };
  const SettingsPage open;
  const auto row=[&](int index){
    ui::Row item;
    if(index==(int)users.size()){ item.label=tr("Create a user"); item.icon=ui::Icon::Plus; return item; }
    const VitaUser &user=users[(size_t)index];
    item.label=user.name;
    item.icon=ui::Icon::Players;
    item.kind=ui::Row::Opens;
    item.value=user.id==active?uiText("Selected"):user.id;
    if(user.id==active) item.valueColor=ui::GOOD;
    return item;
  };
  ui::List list;
  const PageScope page([&]{
    const int create=(int)users.size();
    list.Layout(drawPageFrame(uiText("Users")),create+1,{{0,""},{create,""}},g_rail!=nullptr);
    drawRows(list,sel,row);
    if(users.empty()){
      const SDL_FRect rect=list.RowRect(create);
      ui::Wrapped(rect.x+16,rect.y+rect.h+20,rect.w-32,tr("Vita3K creates a default user on first launch"),18,3,ui::SOFT);
    }
  });
  for(;;){
    if(!beginUiFrame()||railLeaving()) return;
    SDL_Event event; navRepeat();
    while(pollUiEvent(event)){
      const RowInput input=rowInput(event,list,(int)users.size()+1,sel,row);
      if(input.kind==RowInput::Back) return;
      if(input.kind==RowInput::Button&&input.value==BTN_X)
        showHelpCard("Users","Vita users","User profiles",
          "Each user has its own save data and trophies. The selected user is the one every game is launched as. "
          "Vita3K creates a default user the first time a game runs if none exists.",nullptr,"Launcher section");
      if(input.kind!=RowInput::Choose) continue;
      if(sel==(int)users.size()) createUser();
      else userPage(VitaUser(users[(size_t)sel]));
      if(railLeaving()) return;
      users=loadVitaUsers();
      active=currentUserId();
      sel=std::clamp(sel,0,(int)users.size());
    }
    g_page();
    drawPageHints({{"A",sel==(int)users.size()?"Select":"Open"},{"X","Info"},{"B","Back"}});
    drawFadeIn(); presentUi(); waitForNextFrame();
  }
}

static void runSettingsRoot(const char *ctx){
  struct Page { ui::Icon icon; const char *label; int screen; std::function<void()> open; };
  static const ui::Icon icons[SCR_COUNT]={ui::Icon::Frames,ui::Icon::System,ui::Icon::Display,ui::Icon::Sound,
                                          ui::Icon::Settings,ui::Icon::Network,ui::Icon::Pad,ui::Icon::Pad};
  const bool global=!(ctx&&*ctx);
  std::vector<Page> pages;
  if(global) pages={{ui::Icon::Brush,"Launcher",-1,launcherSettingsScreen},
                    {ui::Icon::Folder,"Library & storage",-1,libraryStorageScreen},
                    {ui::Icon::Players,"Users",-1,usersScreen}};
  for(int screen:{SCR_FRAMEGEN,SCR_EMULATION,SCR_GRAPHICS,SCR_AUDIO,SCR_SYSTEM,SCR_NETWORK,SCR_CONTROLLER})
    pages.push_back({icons[screen],g_screens[screen].title,screen,[=]{ runSettings(screen,ctx); }});
  static int savedSelection[2]={};
  int &saved=savedSelection[global?0:1];
  Rail rail;
  for(const Page &page:pages) rail.categories.push_back({page.icon,page.label});
  rail.detail=global?"Global settings":ctx;
  rail.selected=std::clamp(saved,0,(int)pages.size()-1);
  rail.info=[&](int index){
    const Page &page=pages[index];
    const std::string_view label=page.label;
    if(page.screen>=0)
      showHelpCard(global?"Settings":"Per-game settings",page.label,"Vita3K setting category",settingsCategoryDescription(page.screen),
                   nullptr,global?"Global emulator settings":"Game override");
    else if(label=="Launcher")
      showHelpCard("Settings",page.label,"Launcher settings",
                   "Appearance, rotation, library grid, animations, sounds, artwork downloads, and launcher updates.",nullptr,"Launcher section");
    else if(label=="Library & storage")
      showHelpCard("Settings",page.label,"Storage tools",
                   "Full SD, USB, and SMB file management, Vita content installation, firmware setup, and network-share management.",nullptr,"Launcher section");
    else
      showHelpCard("Settings",page.label,"User profiles",
                   "Creates, renames, deletes, and selects Vita users. Each user owns its own save data and trophies.",nullptr,"Launcher section");
  };
  beginScreenFx();
  g_rail=&rail;
  while(!g_exitRequested){
    rail.jump=-1;
    pages[rail.selected].open();
    if(rail.jump<0||rail.left||g_pendingInstall||g_updateInstallExitRequested) break;
    rail.selected=rail.jump;
  }
  saved=rail.selected;
  g_rail=nullptr;
  beginScreenFx();
}

static bool toastVisible(){ return !g_toastMessage.empty()&&!SDL_TICKS_PASSED(SDL_GetTicks(),g_toastUntil); }

static void drawToastOverlay(){
  if(!toastVisible()){g_toastMessage.clear();return;}
  const float width=std::min(SW-ui::Margin()*2,ui::TextWidth(g_toastMessage,20)+64);
  const SDL_FRect box{(SW-width)/2,pageBottom()-52,width,56};
  ui::Shadow(box,28);
  ui::Round(box,28,ui::POPUP);
  ui::Line({box.x+32,box.y,box.w-62,box.h},g_toastMessage,20,ui::INK,0,true);
}

static void toast(const char *msg) {
  g_toastMessage=msg?msg:"";
  g_toastUntil=SDL_GetTicks()+1800;
  wakeUi();
}
static void toastStatic(const char *msg){
  const std::string_view shown=LauncherLocalization::Translate(msg?msg:"");
  toast(shown.data());
}

static void drawPopupPage(){
  if(g_page) g_page();
  else { clearUiBackground(); fillRect(0,0,SW,SH,{6,11,21,110}); }
}

// Lines are joined, with an empty one for a gap.
static std::string joinLines(const std::vector<std::string> &lines){
  std::string text;
  for(const std::string &line:lines) text+=(text.empty()?"":"\n")+line;
  while(!text.empty()&&text.back()=='\n') text.pop_back();
  return text;
}

static void modalMessage(const char *title, const std::vector<std::string> &lines) {
  constexpr float inset=28;
  const float width=ui::PopupWidth(800);
  const std::string heading=uiText(title);
  const auto text=ui::Wrap(joinLines(lines),width-inset*2,20);
  const int visible=std::min(g_launcherPortrait?24:12,(int)text.size()),last=(int)text.size()-visible;
  const float lineHeight=ui::LineHeight(20)+2;
  int top=0;
  for (;;) {
    if (!beginUiFrame()) return;
    SDL_Event e;
    navRepeat();
    while (pollUiEvent(e)) {
      pumpStick(e);
      int tx=0,ty=0;
      const TouchKind touch=touchFeed(e,&tx,&ty);
      if(touch==TOUCH_TAP) return;
      if(touch==TOUCH_SCROLL_UP||touch==TOUCH_SCROLL_DOWN) top+=(touch==TOUCH_SCROLL_UP?1:-1)*g_touchScrollSteps;
      if (e.type == SDL_CONTROLLERBUTTONDOWN) {
        if(e.cbutton.button == BTN_CONFIRM || e.cbutton.button == BTN_CANCEL) return;
        if(e.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_DOWN) top++;
        if(e.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_UP) top--;
      }
      top=std::clamp(top,0,last);
    }
    drawPopupPage();
    const SDL_FRect box=ui::Popup(width,92+visible*lineHeight+20);
    ui::Line({box.x+inset,box.y+22,box.w-inset*2,40},heading,25,ui::INK,-1,true,true);
    for(int line=0;line<visible;line++)
      ui::Line({box.x+inset,box.y+78+line*lineHeight,box.w-inset*2,lineHeight},text[top+line],20,ui::SOFT);
    if(last){
      const float track=visible*lineHeight,thumb=std::max(24.f,track*visible/text.size());
      ui::Round({box.x+box.w-14,box.y+80+(track-thumb)*top/last,4,thumb},2,ui::ACCENT);
    }
    drawFooterHints({{"A","Continue"}});
    presentUi(); waitForNextFrame();
  }
}

static std::string uiText(const char *text){
  return std::string(LauncherLocalization::Translate(text?text:""));
}

static void modalMessageStatic(const char *title,std::initializer_list<const char*> lines){
  std::vector<std::string> translated;translated.reserve(lines.size());
  for(const char *line:lines)translated.emplace_back(uiText(line));
  modalMessage(title,translated);
}

static bool confirmBox(const char *title, const std::vector<std::string> &lines,const char *danger) {
  constexpr float inset=26,buttonHeight=56;
  const float width=ui::PopupWidth(620),buttonWidth=(width-inset*2-12)/2;
  const std::string heading=uiText(title);
  const auto text=ui::Wrap(joinLines(lines),width-inset*2,20);
  const int count=std::min(9,(int)text.size());
  const float lineHeight=ui::LineHeight(20)+2,height=92+count*lineHeight+18+buttonHeight+inset;
  const SDL_FRect box=ui::PopupRect(width,height);
  const SDL_FRect no{box.x+inset,box.y+height-buttonHeight-inset,buttonWidth,buttonHeight};
  const SDL_FRect yes{no.x+buttonWidth+12,no.y,buttonWidth,buttonHeight};
  bool choice=danger==nullptr;
  for(;;){
    if (!beginUiFrame()) return false;
    SDL_Event e;
    navRepeat();
    while(pollUiEvent(e)){
      pumpStick(e);
      int tx=0,ty=0;
      if(touchFeed(e,&tx,&ty)==TOUCH_TAP){
        if(ui::Contains(yes,(float)tx,(float)ty)) return true;
        if(ui::Contains(no,(float)tx,(float)ty)) return false;
      }
      if(e.type==SDL_CONTROLLERBUTTONDOWN){
        if(e.cbutton.button==BTN_CONFIRM) return choice;
        if(e.cbutton.button==BTN_CANCEL) return false;
        if(e.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_LEFT) choice=false;
        if(e.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_RIGHT) choice=true;
      }
    }
    drawPopupPage();
    ui::Popup(width,height);
    ui::Line({box.x+inset,box.y+22,width-inset*2,40},heading,25,ui::INK,-1,true,true);
    for(int line=0;line<count;line++)
      ui::Line({box.x+inset,box.y+78+line*lineHeight,width-inset*2,lineHeight},text[line],20,ui::SOFT);
    ui::Button(no,tr(danger?"Cancel":"No"),!choice);
    ui::Button(yes,tr(danger?danger:"Yes"),choice,danger?ui::RED:ui::INK);
    drawFooterHints({{"A","Select"},{"B","Back"}});
    presentUi(); waitForNextFrame();
  }
}

static bool confirmBoxStatic(const char *title,std::initializer_list<const char*> lines,const char *danger){
  std::vector<std::string> translated;translated.reserve(lines.size());
  for(const char *line:lines)translated.emplace_back(uiText(line));
  return confirmBox(title,translated,danger);
}

#ifndef __SWITCH2__
static void vistaOffer(){
  SDL_Texture *logo=takeTexture(ui::LoadPicture("romfs:/vista.png"));
  constexpr float inset=28,logoSize=120,buttonHeight=56,textX=inset+logoSize+24;
  const float width=ui::PopupWidth(780),bodyWidth=width-textX-inset,buttonWidth=(width-inset*2-12)/2;
  const std::string body=uiText("Vista runs Vita games natively instead of translating their code, so they run faster.")+"\n\n"+
    uiText("It needs Xenosphere for your Atmosphère version, and can move your games over on its first start.");
  const float textHeight=ui::Wrap(body,bodyWidth,20).size()*ui::LineHeight(20);
  const float height=inset+std::max(logoSize,48+textHeight)+24+buttonHeight+inset;
  const SDL_FRect box=ui::PopupRect(width,height);
  const SDL_FRect later{box.x+inset,box.y+height-buttonHeight-inset,buttonWidth,buttonHeight};
  const SDL_FRect get{later.x+buttonWidth+12,later.y,buttonWidth,buttonHeight};
  const SDL_FRect cancel{later.x,later.y,width-inset*2,buttonHeight};
  LauncherTransfer transfer;
  std::atomic_bool done{false};
  std::thread worker;
  std::optional<StayAwake> awake;
  std::string error;
  bool downloading=false,ok=false,choice=true;
  for(;;){
    if(!beginUiFrame()){transfer.cancel=true;break;}
    SDL_Event e;
    navRepeat();
    bool start=false,close=false;
    while(pollUiEvent(e)){
      pumpStick(e);
      int tx=0,ty=0;
      if(touchFeed(e,&tx,&ty)==TOUCH_TAP){
        if(!downloading&&ui::Contains(get,(float)tx,(float)ty)) start=true;
        else if(ui::Contains(downloading?cancel:later,(float)tx,(float)ty)) close=true;
      }
      if(e.type==SDL_CONTROLLERBUTTONDOWN){
        if(e.cbutton.button==BTN_CONFIRM) (downloading||!choice?close:start)=true;
        if(e.cbutton.button==BTN_CANCEL) close=true;
        if(e.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_LEFT) choice=false;
        if(e.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_RIGHT) choice=true;
      }
    }
    if(start&&!g_networkReady){
      modalMessageStatic("No connection",{"Connect the Switch to the internet to download Vista."});
      continue;
    }
    if(start){
      downloading=true;
      awake.emplace();
      worker=std::thread([&]{ok=LauncherUpdate_DownloadVista(transfer,error);done=true;});
    }
    if(close){
      if(!downloading) break;
      transfer.cancel=true;
    }
    if(downloading&&done) break;

    drawPopupPage();
    ui::Popup(width,height);
    ui::Picture(logo,{box.x+inset,box.y+inset,logoSize,logoSize},14,true);
    const float x=box.x+textX,y=box.y+inset;
    ui::Line({x,y-2,bodyWidth,40},"Vista",27,ui::INK,-1,false,true);
    if(!downloading){
      ui::Wrapped(x,y+48,bodyWidth,body,20,20,ui::SOFT);
      ui::Button(later,tr("Not now"),!choice);
      ui::Button(get,tr("Download"),choice,ui::INK,ui::Icon::Download);
      drawFooterHints({{"A","Select"},{"B","Back"}});
    } else {
      const std::uint64_t got=transfer.downloaded,total=transfer.total;
      char amount[64]{};
      if(total&&!transfer.cancel) snprintf(amount,sizeof(amount),"  %.1f / %.1f MB",got/1048576.0,total/1048576.0);
      ui::Line({x,y+48,bodyWidth,30},uiText(transfer.cancel?"Cancelling...":transfer.reconnecting?"The connection dropped. Trying again...":total?"Downloading Vista":"Connecting...")+amount,20,ui::SOFT);
      ui::Progress({x,y+94,bodyWidth,12},total?(double)got/total:0.0);
      ui::Button(cancel,tr("Cancel"),true);
      drawFooterHints({{"B","Cancel"}});
    }
    presentUi();waitForNextFrame(downloading);
  }
  if(worker.joinable()) worker.join();
  if(logo) SDL_DestroyTexture(logo);
  if(!downloading) return;
  if(ok)
    modalMessageStatic("Vista downloaded",{"Saved to sdmc:/switch/vista/vista.nro.",
      "Install Xenosphere (aks796.github.io/xenosphere), then start Vista from a HOME menu icon."});
  else if(!transfer.cancel)
    modalMessage("Download failed",{uiText(error.c_str())});
}
#endif

static std::string installedReleaseTag(){
  const std::string built=LauncherUpdate_BuiltReleaseTag();
  const std::string stored=trim(storeGet(g_global,INSTALLED_RELEASE_TAG_KEY,""));
  if(stored.empty()||LauncherUpdate_IsNewer(built,stored))return built;
  return stored;
}

static int updatePercent(const LauncherUpdateSnapshot &snapshot) {
  const uint64_t total=snapshot.release.assetSize;
  return total?(int)std::min<uint64_t>(100,snapshot.downloaded*100/total):0;
}

static std::string launcherUpdateStatusText(){
  LauncherUpdateSnapshot snapshot=LauncherUpdate_GetSnapshot();
  switch(snapshot.state){
    case LauncherUpdateState::Checking:return uiText("Checking...");
    case LauncherUpdateState::UpdateAvailable:return uiText("Update available:")+" "+snapshot.release.tag;
    case LauncherUpdateState::UpToDate:return uiText("Up to date");
    case LauncherUpdateState::Downloading:return uiText("Downloading...")+" "+std::to_string(updatePercent(snapshot))+"%";
    case LauncherUpdateState::ReadyToInstall:return uiText("Ready to install");
    case LauncherUpdateState::Installing:return uiText("Installing...");
    case LauncherUpdateState::Installed:return uiText("Installed");
    case LauncherUpdateState::Cancelled:return uiText("Cancelled");
    case LauncherUpdateState::Error:return uiText("Check failed");
    default:return uiText("Installed")+" "+installedReleaseTag();
  }
}

static std::string cleanReleaseNotes(const std::string &notes) {
  std::string text;
  for(char value:notes) if(value!='\r') text+=value=='\t'||((unsigned char)value<0x20&&value!='\n')?' ':value;
  while(!text.empty()&&(text.back()=='\n'||text.back()==' ')) text.pop_back();
  return text;
}

static void runUpdateScreen(){
  if(!g_networkReady){
    modalMessageStatic("Network unavailable",{
      "The launcher update check needs an initialized network connection.",
      "Reconnect the console and restart the launcher before trying again."});
    return;
  }
  LauncherUpdateSnapshot initial=LauncherUpdate_GetSnapshot();
  if(initial.state==LauncherUpdateState::Idle||initial.state==LauncherUpdateState::UpToDate)
    LauncherUpdate_StartCheck(installedReleaseTag());
  const SettingsPage open;
  int scroll=0;
  std::optional<StayAwake> awake;
  beginScreenFx();
  for(;;){
    if(!beginUiFrame())return;
    LauncherUpdateSnapshot snapshot=LauncherUpdate_GetSnapshot();
    const SDL_FRect panel=pagePanel();
    const bool downloading=snapshot.state==LauncherUpdateState::Downloading;
    if(!downloading) awake.reset();
    else if(!awake) awake.emplace();
    const float bodyX=panel.x+30,bodyY=panel.y+112,bodyWidth=panel.w-60,lineHeight=ui::LineHeight(18);
    const int visibleLines=(int)((panel.y+panel.h-(downloading?84:24)-bodyY)/lineHeight);
    const auto notes=snapshot.release.notes.empty()?std::vector<std::string>{}:
      ui::Wrap(cleanReleaseNotes(snapshot.release.notes),bodyWidth-20,18);
    const int maxScroll=std::max(0,(int)notes.size()-visibleLines);
    SDL_Event event;navRepeat();
    while(pollUiEvent(event)){
      pumpStick(event);
      int tx=0,ty=0;const TouchKind touch=touchFeed(event,&tx,&ty);
      if(touch==TOUCH_SCROLL_UP)scroll+=g_touchScrollSteps;
      else if(touch==TOUCH_SCROLL_DOWN)scroll-=g_touchScrollSteps;
      const bool leave=touch==TOUCH_TAP&&ty<ui::TOP-8;
      if(event.type!=SDL_CONTROLLERBUTTONDOWN&&!leave)continue;
      if(leave||event.cbutton.button==BTN_CANCEL){
        if(snapshot.state==LauncherUpdateState::Checking||downloading)LauncherUpdate_Cancel();
        return;
      }
      if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_UP)scroll--;
      if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_DOWN)scroll++;
      if(event.cbutton.button!=BTN_CONFIRM)continue;
      snapshot=LauncherUpdate_GetSnapshot();
      if(snapshot.state==LauncherUpdateState::UpdateAvailable){
        if(!LauncherUpdate_StartDownload(g_launcherNroPath))
          modalMessageStatic("Update",{"The download could not be started."});
      } else if(snapshot.state==LauncherUpdateState::ReadyToInstall){
        LauncherUpdate_RequestInstallation();
        g_updateInstallExitRequested=true;
        return;
      } else if(snapshot.state==LauncherUpdateState::Error||snapshot.state==LauncherUpdateState::Cancelled||
                snapshot.state==LauncherUpdateState::UpToDate||snapshot.state==LauncherUpdateState::Idle){
        LauncherUpdate_StartCheck(installedReleaseTag());
      }
    }
    scroll=std::clamp(scroll,0,maxScroll);

    snapshot=LauncherUpdate_GetSnapshot();
    const std::string installed=uiText("Installed")+" "+installedReleaseTag();
    drawPageFrame("Vita3K-nx Update");
    ui::Round(panel,22,ui::TILE);
    std::string status,detail=installed;
    switch(snapshot.state){
      case LauncherUpdateState::Idle:status=uiText("Ready to check for updates");break;
      case LauncherUpdateState::Checking:status=uiText("Checking GitHub releases...");break;
      case LauncherUpdateState::UpdateAvailable:
        status=uiText("Update available:")+" "+snapshot.release.tag;
        detail+="  -  "+snapshot.release.assetName;break;
      case LauncherUpdateState::UpToDate:status=uiText("You are up to date");break;
      case LauncherUpdateState::Downloading:
        status=uiText(snapshot.reconnecting?"The connection dropped. Trying again...":"Downloading...");detail=snapshot.release.assetName;break;
      case LauncherUpdateState::ReadyToInstall:status=uiText("Download verified");break;
      case LauncherUpdateState::Installing:status=uiText("Installing...");break;
      case LauncherUpdateState::Installed:status=uiText("Update installed");break;
      case LauncherUpdateState::Cancelled:status=uiText("Update cancelled");break;
      case LauncherUpdateState::Error:status=uiText("Update failed");detail=uiText(snapshot.error.c_str());break;
    }
    const bool failed=snapshot.state==LauncherUpdateState::Error;
    ui::Line({bodyX,panel.y+20,bodyWidth,40},status,25,failed?ui::WARNING:ui::INK,-1,true,true);
    if(failed) ui::Wrapped(bodyX,panel.y+64,bodyWidth,detail,20,6,ui::SOFT);
    else {
      ui::Line({bodyX,panel.y+62,bodyWidth,28},detail,18,ui::BLUE,-1,true);
      for(int row=0;row<visibleLines&&scroll+row<(int)notes.size();row++)
        ui::Line({bodyX,bodyY+row*lineHeight,bodyWidth-20,lineHeight},notes[scroll+row],18,ui::SOFT);
      if(maxScroll>0){
        const float track=visibleLines*lineHeight,thumb=std::max(24.f,track*visibleLines/notes.size());
        ui::Round({panel.x+panel.w-14,bodyY+(track-thumb)*scroll/maxScroll,4,thumb},2,ui::ACCENT);
      }
    }
    if(snapshot.state==LauncherUpdateState::Downloading){
      const std::uint64_t total=snapshot.release.assetSize;
      const float barY=panel.y+panel.h-34;
      ui::Progress({bodyX,barY,bodyWidth,12},total?(double)snapshot.downloaded/total:0.0);
      char progress[96];
      snprintf(progress,sizeof(progress),"%d%%  -  %.1f / %.1f MiB",
        updatePercent(snapshot),snapshot.downloaded/1048576.0,total/1048576.0);
      ui::Line({bodyX,barY-36,bodyWidth,28},progress,18,ui::SOFT,0);
    }
    const bool busy=snapshot.state==LauncherUpdateState::Checking||snapshot.state==LauncherUpdateState::Downloading;
    const char *confirm=snapshot.state==LauncherUpdateState::UpdateAvailable?"Download":
      snapshot.state==LauncherUpdateState::ReadyToInstall?"Install & Exit":
      failed||snapshot.state==LauncherUpdateState::Cancelled||snapshot.state==LauncherUpdateState::UpToDate?"Check Again":nullptr;
    std::vector<FootItem> hints;
    if(confirm) hints.push_back({"A",confirm});
    hints.push_back({"B",busy?"Cancel":"Back"});
    drawFooterHints(hints);
    drawFadeIn();presentUi();waitForNextFrame();
  }
}

static void pollUpdateNotification(){
  LauncherUpdateSnapshot snapshot=LauncherUpdate_GetSnapshot();
  if(snapshot.state==LauncherUpdateState::UpdateAvailable&&!snapshot.release.tag.empty()&&snapshot.release.tag!=g_updateNotifiedTag){
    g_updateNoticeTag=snapshot.release.tag;g_updateNotifiedTag=snapshot.release.tag;
    g_updateNoticeUntil=SDL_GetTicks()+9000;
  }
}

static void drawUpdateNotification(){
  if(g_updateNoticeTag.empty()||SDL_TICKS_PASSED(SDL_GetTicks(),g_updateNoticeUntil)){g_updateNoticeTag.clear();return;}
  const float width=ui::PopupWidth(560);
  const SDL_FRect box{SW-ui::Margin()-width,pageBottom()-82,width,88};
  ui::Shadow(box,22);
  ui::Round(box,22,ui::POPUP);
  ui::Symbol(ui::Icon::Download,box.x+42,box.y+box.h/2,36,ui::GREEN);
  ui::Line({box.x+78,box.y+12,box.w-100,34},"Vita3K-nx "+g_updateNoticeTag,21,ui::INK,-1,true,true);
  ui::Line({box.x+78,box.y+44,box.w-100,28},uiText("Settings > Launcher > Check for Updates"),17,ui::SOFT,-1,true);
}

static const char *gridDbErrorText(int result) {
  if(result==GRIDDB_NO_KEY) return "The SteamGridDB API key was rejected.";
  if(result==GRIDDB_NO_NET) return "Could not connect to SteamGridDB.";
  if(result==GRIDDB_NOT_FOUND) return "No matching artwork was found.";
  return "SteamGridDB returned an unexpected error.";
}

// A picture beside a page's content, or above it on an upright page.
static SDL_FRect artworkPanel(bool background=false){
  if(g_launcherPortrait) return {ui::Margin(),ui::TOP,SW-ui::Margin()*2,background?387.f:430.f};
  return {ui::Margin(),ui::TOP,background?680.f:300.f,background?383.f:430.f};
}
static SDL_FRect contentPanel(const SDL_FRect &art){
  if(g_launcherPortrait) return {art.x,art.y+art.h+18,art.w,pageBottom()-art.y-art.h-18};
  return {art.x+art.w+18,ui::TOP,SW-ui::Margin()-art.x-art.w-18,pageBottom()-ui::TOP};
}
static void drawArtworkPreview(SDL_Texture *texture,const SDL_FRect &panel,const std::string &missing,bool framed=false){
  ui::Panel(panel);
  const SDL_FRect picture{panel.x+20,panel.y+20,panel.w-40,panel.h-40};
  ui::Round(picture,12,ui::FAINT);
  if(texture){
    SDL_SetTextureAlphaMod(texture,255); SDL_SetTextureColorMod(texture,255,255,255);
    if(framed) ui::Framed(texture,picture,12,20);
    else ui::Picture(texture,picture,12,false);
  } else ui::Wrapped(picture.x+10,picture.y+picture.h/2-ui::LineHeight(20),picture.w-20,missing,20,3,ui::SOFT,0);
}
static void drawGamePreview(Game &game){
  g_cover_budget=1;ensureCover(game);
  drawArtworkPreview(game.cover,artworkPanel(),tr("NO COVER"),!game.hasCover||g_launcherPortrait);
}
static int chooseCoverArtwork(const std::vector<GridDbArtwork> &artworks,const char *gameName,bool background=false) {
  if(artworks.empty()) return -1;
  const int count=(int)artworks.size();
  const SDL_FRect previewPanel=artworkPanel(background),area=contentPanel(previewPanel);
  const std::string temporary=std::string(COVERS_DIR)+"/.sgdb-preview.img";
  int sel=0;
  SDL_Texture *preview=nullptr;
  bool previewFailed=false;
  ui::List list;
  const auto row=[&](int index){
    ui::Row item;
    item.label=uiText("Artwork")+" "+std::to_string(index+1);
    if(artworks[index].width>0&&artworks[index].height>0)
      item.value=std::to_string(artworks[index].width)+"x"+std::to_string(artworks[index].height);
    return item;
  };
  const PageScope page([&]{
    drawPageFrame(uiText(background?"Choose background artwork":"Choose cover artwork"),gameName?gameName:"");
    drawArtworkPreview(preview,previewPanel,previewFailed?tr("Preview unavailable"):"");
    list.Layout(area,count);
    list.Draw(sel,row);
  });
  auto releasePreview=[&](){ if(preview) SDL_DestroyTexture(preview); preview=nullptr; remove(temporary.c_str()); };
  auto loadPreview=[&](int index){
    releasePreview(); previewFailed=false;
    const std::string &url=artworks[index].thumbnailUrl.empty()?artworks[index].url:artworks[index].thumbnailUrl;
    int result=GRIDDB_CANCELLED;
    runCancellableTask("Loading artwork preview",gameName?gameName:"",
      [&](const std::atomic_bool &cancel){ result=griddb_download_image(url,temporary,&cancel); });
    if(result==GRIDDB_OK) preview=loadFittedTexture(temporary,(int)previewPanel.w-40,(int)previewPanel.h-40);
    previewFailed=preview==nullptr; remove(temporary.c_str());
  };
  mkdir(COVERS_DIR,0777);
  loadPreview(0);
  for(;;){
    if(!beginUiFrame()){ releasePreview(); return -1; }
    SDL_Event event; navRepeat();
    while(pollUiEvent(event)){
      const int previous=sel;
      const RowInput input=rowInput(event,list,count,sel,row);
      if(input.kind==RowInput::Back){ releasePreview(); return -1; }
      // A touch only shows the artwork; the button or a second touch takes it.
      if(input.kind==RowInput::Choose&&sel==previous){ releasePreview(); return sel; }
      if(sel!=previous) loadPreview(sel);
    }
    g_page();
    drawFooterHints({{"A","Use artwork"},{"B",background?"Skip background":"Back"}});
    presentUi(); waitForNextFrame();
  }
}

static std::string steamGridDbKey(){
  return trim(storeGet(g_global,"Wrapper/SteamGridDBKey",""));
}

static bool promptAndSaveSteamGridDbKey(const char *header,bool allowEmpty){
  const std::string current=steamGridDbKey();char value[256];
  if(!promptTextAdvanced(tr(header),current.c_str(),value,sizeof(value),true,allowEmpty))return false;
  const std::string normalized=trim(value);
  if(!allowEmpty&&normalized.empty())return false;
  storeSet(g_global,"Wrapper/SteamGridDBKey",normalized.c_str());storeSave(g_global,LAUNCHER_INI);
  return true;
}

static void downloadCover(Game &g,const SDL_FRect &row) {
  std::string key=steamGridDbKey();
  if (key.empty()) {
    if(promptAndSaveSteamGridDbKey("Enter your free SteamGridDB API key",false)) key=steamGridDbKey();
    else { toastStatic("A SteamGridDB API key is required"); return; }
  }
  mkdir(COVERS_DIR, 0777);
  std::string query=g.title;
  GridDbGameResult selectedGame;
  for(;;){
    std::vector<GridDbGameResult> matches;
    int searchResult=GRIDDB_CANCELLED;
    if(!runCancellableTask("Download cover","Searching SteamGridDB...",
       [&](const std::atomic_bool &cancel){ searchResult=griddb_search_games(key,query,matches,&cancel); })) return;
    if(searchResult==GRIDDB_NO_KEY){
      if(!promptAndSaveSteamGridDbKey("SteamGridDB API key rejected",false)) return;
      key=steamGridDbKey();
      continue;
    }
    if(searchResult!=GRIDDB_OK&&searchResult!=GRIDDB_NOT_FOUND){
      modalMessage("Cover search failed",{uiText(gridDbErrorText(searchResult))});
      return;
    }
    std::vector<std::string> labels={uiText("Custom search...")};
    for(const auto &match:matches) labels.push_back(match.name);
    std::vector<const char*> names;
    names.reserve(labels.size());
    for(const auto &label:labels) names.push_back(label.c_str());
    int gameIndex=dropdown(row,names.data(),(int)names.size(),-1);
    if(gameIndex<0) return;
    if(gameIndex==0){
      char custom[256];
      if(!promptText(tr("Custom SteamGridDB search"),query.c_str(),custom,sizeof(custom))) continue;
      std::string nextQuery=trim(custom);
      if(!nextQuery.empty()) query=std::move(nextQuery);
      continue;
    }
    selectedGame=matches[gameIndex-1];
    break;
  }

  std::vector<GridDbArtwork> artworks;
  int result=GRIDDB_CANCELLED;
  if(!runCancellableTask("Download cover","Loading available artwork...",
     [&](const std::atomic_bool &cancel){ result=griddb_fetch_artworks(key,selectedGame.id,artworks,&cancel); })) return;
  if(result!=GRIDDB_OK){ modalMessage("Artwork search failed",{uiText(gridDbErrorText(result))}); return; }
  int artworkIndex=chooseCoverArtwork(artworks,selectedGame.name.c_str());
  if(artworkIndex<0) return;

  const bool continueArtwork=runCancellableTask("Download cover","Downloading selected cover...",
     [&](const std::atomic_bool &cancel){ result=griddb_download_image(artworks[artworkIndex].url,coverPath(g),&cancel); });
  if(result!=GRIDDB_OK){ if(continueArtwork) toastStatic("Cover download failed"); return; }
  reloadCover(g);
  storeSet(g_global,artworkKey(g,"GameId").c_str(),std::to_string(selectedGame.id).c_str());
  storeSet(g_global,artworkKey(g,"BackgroundMissing").c_str(),"false");
  storeSave(g_global,LAUNCHER_INI);
  if(!continueArtwork) return;
  std::vector<GridDbArtwork> backgrounds;
  if(!runCancellableTask("Loading background artwork",selectedGame.name.c_str(),
     [&](const std::atomic_bool &cancel){ result=griddb_fetch_backgrounds(key,selectedGame.id,backgrounds,&cancel); })) return;
  if(result==GRIDDB_NOT_FOUND){
    storeSet(g_global,artworkKey(g,"BackgroundMissing").c_str(),"true");
    storeSave(g_global,LAUNCHER_INI);
    toastStatic("Cover downloaded. No background artwork was found."); return;
  }
  if(result!=GRIDDB_OK){
    modalMessage("Background search failed",{uiText("Cover downloaded"),uiText(gridDbErrorText(result))}); return;
  }
  const int backgroundIndex=chooseCoverArtwork(backgrounds,selectedGame.name.c_str(),true);
  if(backgroundIndex<0){ toastStatic("Cover downloaded"); return; }
  runCancellableTask("Downloading selected background",selectedGame.name.c_str(),
     [&](const std::atomic_bool &cancel){ result=griddb_download_image(backgrounds[backgroundIndex].url,backgroundPath(g),&cancel); });
  if(result==GRIDDB_OK){ reloadBackground(g); toastStatic("Cover and background downloaded"); }
  else if(result!=GRIDDB_CANCELLED)
    modalMessage("Background download failed",{uiText("Cover downloaded"),uiText(gridDbErrorText(result))});
}

static void importCoverFromFile(Game &g){
  const std::string selected=browseCoverImage(parentFolder(g.path));if(selected.empty())return;
  mkdir(COVERS_DIR,0777);const std::string destination=coverPath(g),temporary=destination+".tmp";
  bool imported=false;std::string reason,detail;
  if(!runCancellableTask("Importing local cover",fileNameOf(selected),[&](const std::atomic_bool &cancel){
    const auto fail=[&](const char *message,const char *technical=nullptr){reason=message;if(technical)detail=technical;remove(temporary.c_str());};
    struct stat info{};if(cancel.load())return;
    if(stat(selected.c_str(),&info)!=0||!S_ISREG(info.st_mode)){fail("The selected cover file is unavailable.",strerror(errno));return;}
    if(info.st_size<1||(uint64_t)info.st_size>32ull*1024*1024){fail("The selected cover file is too large.");return;}
    if(!recoverAtomicFile(destination)){fail("Vita3K could not prepare the cover file safely.",strerror(errno));return;}
    using Surface=std::unique_ptr<SDL_Surface,decltype(&SDL_FreeSurface)>;
    Surface source{IMG_Load(selected.c_str()),SDL_FreeSurface};if(!source){fail("The selected file is not a supported image.",IMG_GetError());return;}
    if(source->w<=0||source->h<=0||source->w>8192||source->h>8192||(uint64_t)source->w*(uint64_t)source->h>16ull*1024*1024){fail("The selected image dimensions are too large.");return;}
    if(cancel.load())return;
    Surface converted{SDL_ConvertSurfaceFormat(source.get(),SDL_PIXELFORMAT_RGBA32,0),SDL_FreeSurface};source.reset();
    if(!converted||IMG_SavePNG(converted.get(),temporary.c_str())!=0){fail("Vita3K could not convert the selected image to PNG.",IMG_GetError());return;}
    converted.reset();if(cancel.load()){remove(temporary.c_str());return;}
    Surface verify{IMG_Load(temporary.c_str()),SDL_FreeSurface};if(!verify||verify->w<=0||verify->h<=0){fail("Vita3K could not verify the converted cover.",IMG_GetError());return;}verify.reset();
    FILE *saved=fopen(temporary.c_str(),"rb+");if(!saved){fail("Vita3K could not save the converted cover.",strerror(errno));return;}
    const bool synced=fsync(fileno(saved))==0,closed=fclose(saved)==0;if(!synced||!closed){fail("Vita3K could not save the converted cover.",strerror(errno));return;}
    if(cancel.load()){remove(temporary.c_str());return;}if(!replaceAtomic(destination,temporary)){fail("Vita3K could not replace the current cover safely.",strerror(errno));return;}imported=true;
  }))return;
  if(imported){reloadCover(g);toastStatic("Cover imported");return;}
  std::vector<std::string> lines{std::string(LauncherLocalization::Translate(reason.empty()?"The selected cover could not be imported safely.":reason))};if(!detail.empty())lines.push_back(detail);
  modalMessage("Cover import failed",lines);
}

static void coverSettings(Game &g){
  int selection=0;
  const SDL_FRect content=contentPanel(artworkPanel());
  const float height=g_launcherPortrait?230:206;
  const SDL_FRect cards[2]={{content.x,content.y,content.w,height},{content.x,content.y+height+18,content.w,height}};
  static const char *titles[2]={"Download from SteamGridDB","Import cover from file"};
  static const char *kinds[2]={"Online artwork","Local image"};
  static const char *descriptions[2]={"Search SteamGridDB and replace this game's custom cover with selected online artwork.","Choose a PNG, JPEG, WebP or BMP image from SD, USB or SMB storage. It is validated and saved safely as PNG."};
  const auto removeCustom=[&]{
    const std::string path=coverPath(g);
    if(!regularFileExists(path)||!confirmBox("Remove custom cover?",{uiText("The downloaded or imported cover will be deleted."),uiText("The launcher will use the game's embedded artwork when available.")},"Remove"))return;
    if(remove(path.c_str())!=0&&errno!=ENOENT)modalMessage("Cover removal failed",{strerror(errno)});
    else{fsdevCommitDevice("sdmc");reloadCover(g);toastStatic("Custom cover removed");}
  };
  bool hasCustom=regularFileExists(coverPath(g));
  const PageScope page([&]{
    drawPageFrame(uiText("Cover settings"),g.title);
    drawGamePreview(g);
    for(int index=0;index<2;index++){
      const SDL_FRect &card=cards[index];const bool current=index==selection;
      ui::Panel(card,current);
      ui::Symbol(index?ui::Icon::Folder:ui::Icon::Download,card.x+42,card.y+42,44,index?ui::ORANGE:ui::BLUE);
      const float x=card.x+84,width=card.w-84-24;
      ui::Line({x,card.y+20,width,24},tr(kinds[index]),17,ui::SOFT);
      ui::Line({x,card.y+44,width,36},tr(titles[index]),23,ui::INK,-1,current,true);
      ui::Wrapped(x,card.y+92,width,tr(descriptions[index]),18,g_launcherPortrait?5:4,ui::SOFT);
    }
  });
  beginScreenFx();
  for(;;){
    if(!beginUiFrame())return;
    SDL_Event event;navRepeat();
    while(pollUiEvent(event)){
      pumpStick(event);int tx=0,ty=0;const TouchKind touch=touchFeed(event,&tx,&ty);bool choose=false;
      if(touch==TOUCH_TAP){
        if(ty<ui::TOP-8)return;
        for(int index=0;index<2;index++)if(ui::Contains(cards[index],(float)tx,(float)ty)){selection=index;choose=true;}
      }
      if(event.type==SDL_CONTROLLERBUTTONDOWN){
        if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_LEFT||event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_UP)selection=0;
        else if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_RIGHT||event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_DOWN)selection=1;
        else if(event.cbutton.button==BTN_CONFIRM)choose=true;
        else if(event.cbutton.button==BTN_Y&&hasCustom){removeCustom();hasCustom=regularFileExists(coverPath(g));}
        else if(event.cbutton.button==BTN_CANCEL)return;
      }
      if(choose){if(selection==0)downloadCover(g,cards[0]);else importCoverFromFile(g);hasCustom=regularFileExists(coverPath(g));}
    }
    g_page();
    if(hasCustom)drawFooterHints({{"A","Choose"},{"Y","Remove"},{"B","Back"}});
    else drawFooterHints({{"A","Choose"},{"B","Back"}});
    drawFadeIn();presentUi();waitForNextFrame();
  }
}
// (the emulator reads the same file)
static void downloadCompatibilityDatabase(){
  if(!g_networkReady){toastStatic("No network connection is available");return;}
  int result=COMPATDB_NO_NET;
  if(!runCancellableTask("Compatibility database",
        "Checking Vita3K for a newer compatibility database",
        [&](const std::atomic_bool &cancel){result=compatdb_update(CACHE_DIR,&cancel);}))
    return;
  switch(result){
    case COMPATDB_OK:{
      char message[128];
      snprintf(message,sizeof(message),tr("%d titles in the compatibility database"),compatdb_count());
      toast(message);
      break;
    }
    case COMPATDB_UP_TO_DATE: toastStatic("The compatibility database is already up to date");break;
    case COMPATDB_CANCELLED:  break;
    case COMPATDB_BAD_DATA:   toastStatic("The downloaded compatibility database was unreadable");break;
    case COMPATDB_WRITE_FAILED: toastStatic("Could not save the compatibility database");break;
    default: toastStatic("Could not reach the compatibility database");break;
  }
}

static void downloadAllCovers() {
  std::string key=steamGridDbKey();
  if(key.empty()){
    if(promptAndSaveSteamGridDbKey("Enter your free SteamGridDB API key",false)) key=steamGridDbKey();
    else { toastStatic("A SteamGridDB API key is required"); return; }
  }
  mkdir(COVERS_DIR,0777);
  struct CoverJob { std::string gameKey,title,cover,background; long id=0; };
  struct ArtworkResult { std::string gameKey; long id=0; bool cover=false,background=false,backgroundMissing=false; };
  std::vector<CoverJob> pending;
  for(const Game &game:g_games){
    const bool cover=!regularFileExists(coverPath(game));
    const bool background=!regularFileExists(backgroundPath(game))&&
        strcmp(storeGet(g_global,artworkKey(game,"BackgroundMissing").c_str(),"false"),"true");
    if(cover||background)
      pending.push_back({game.key,game.title,cover?coverPath(game):std::string{},background?backgroundPath(game):std::string{},
                        strtol(storeGet(g_global,artworkKey(game,"GameId").c_str(),"0"),nullptr,10)});
  }
  if(pending.empty()){ toastStatic("All artwork already downloaded"); return; }
  int ok=0,fail=0,result=GRIDDB_OK;
  std::vector<ArtworkResult> downloaded;
  std::atomic_size_t current{0};
  const bool finished=runCancellableTask("Downloading artwork",{},[&](const std::atomic_bool &cancel){
    for(size_t index=0;index<pending.size()&&!cancel&&result!=GRIDDB_NO_KEY&&result!=GRIDDB_NO_NET;index++){
      const CoverJob &job=pending[index];
      current=index;
      ArtworkResult saved;saved.gameKey=job.gameKey;saved.id=job.id;
      result=GRIDDB_OK;
      if(saved.id<=0){
        std::vector<GridDbGameResult> matches;
        result=griddb_search_games(key,job.title,matches,&cancel);
        if(result==GRIDDB_OK) saved.id=matches.front().id;
      }
      if(result!=GRIDDB_OK){
        if(result!=GRIDDB_CANCELLED) fail++;
        continue;
      }
      bool failed=false;
      if(!job.cover.empty()){
        std::vector<GridDbArtwork> artworks;
        result=griddb_fetch_artworks(key,saved.id,artworks,&cancel);
        if(result==GRIDDB_OK) result=griddb_download_image(artworks.front().url,job.cover,&cancel);
        saved.cover=result==GRIDDB_OK;
        failed=result!=GRIDDB_OK&&result!=GRIDDB_CANCELLED;
      }
      if(!job.background.empty()&&!cancel){
        result=griddb_fetch_background(key,saved.id,job.background,&cancel);
        saved.background=result==GRIDDB_OK;saved.backgroundMissing=result==GRIDDB_NOT_FOUND;
        failed|=result!=GRIDDB_OK&&result!=GRIDDB_NOT_FOUND&&result!=GRIDDB_CANCELLED;
      }
      if(saved.cover||saved.background) ok++;
      if(failed) fail++;
      downloaded.emplace_back(std::move(saved));
    }
  },[&]{ return std::to_string(current+1)+" / "+std::to_string(pending.size())+"  -  "+pending[current].title; });
  for(const auto &saved:downloaded) if(Game *game=findGameByKey(saved.gameKey)){
    storeSet(g_global,artworkKey(*game,"GameId").c_str(),std::to_string(saved.id).c_str());
    if(saved.background||saved.backgroundMissing)
      storeSet(g_global,artworkKey(*game,"BackgroundMissing").c_str(),saved.backgroundMissing?"true":"false");
    if(saved.cover) reloadCover(*game);
    if(saved.background) reloadBackground(*game);
  }
  storeSave(g_global,LAUNCHER_INI);
  if(result==GRIDDB_NO_KEY||result==GRIDDB_NO_NET){
    modalMessage("Artwork search failed",{uiText(gridDbErrorText(result))});
    return;
  }
  char message[128]; snprintf(message,sizeof(message),tr("Artwork: %d updated, %d failed%s"),ok,fail,finished?"":tr(" (cancelled)"));
  toast(message);
}

#ifndef __SWITCH2__
// For a shortcut's icon: the game's own, its cover, or one from SteamGridDB.
static bool pickIcon(Game &g, char *outPath, size_t outSize) {
  std::string base = std::string(DATA_DIR) + "/forwarders", tmp = base + "/iconpick";
  mkdir(base.c_str(),0777); mkdir(tmp.c_str(),0777);
  std::vector<FolderEntry> previous;
  ListFolder(tmp,previous);
  for(const FolderEntry &entry:previous) remove((tmp+"/"+entry.name).c_str());
  std::vector<std::string> paths;
  for(const std::string &path:{g.iconPath,coverPath(g)}) if(regularFileExists(path)) paths.push_back(path);
  const std::string key=steamGridDbKey();
  if(!key.empty()){
    int result=GRIDDB_OK;
    long id=strtol(storeGet(g_global,artworkKey(g,"GameId").c_str(),"0"),nullptr,10);
    std::vector<std::string> icons;
    const bool finished=runCancellableTask("Choose an icon","Fetching icons from SteamGridDB...",[&](const std::atomic_bool &cancel){
      if(id<=0){
        std::vector<GridDbGameResult> matches;
        result=griddb_search_games(key,g.title,matches,&cancel);
        if(result==GRIDDB_OK) id=matches.front().id;
      }
      if(result==GRIDDB_OK) result=griddb_fetch_icons(key,id,tmp,14,icons,&cancel);
    });
    paths.insert(paths.end(),icons.begin(),icons.end());
    if(finished&&result!=GRIDDB_OK&&result!=GRIDDB_NOT_FOUND) toastStatic(gridDbErrorText(result));
  }
  if(paths.empty()){ toastStatic("No icon found - add a SteamGridDB key or download a cover first"); return false; }
  const int n=(int)paths.size();
  std::vector<SDL_Texture*> tex(n,nullptr);
  for(int i=0;i<n;i++) tex[i]=takeTexture(ui::HomeMenuIcon(paths[i]));
  const int cols=std::max(1,std::min(n,g_launcherPortrait?3:5)),rows=(n+cols-1)/cols;
  const SDL_FRect area{ui::Margin(),ui::TOP+8,SW-ui::Margin()*2,pageBottom()-ui::TOP-8};
  const float gap=24,cell=std::max(72.f,std::min({200.f,(area.w-(cols-1)*gap)/cols,(area.h-(rows-1)*gap)/rows}));
  const float x0=area.x+(area.w-cols*cell-(cols-1)*gap)/2,y0=area.y+std::max(0.f,(area.h-rows*cell-(rows-1)*gap)/2);
  std::vector<SDL_FRect> cells;
  for(int i=0;i<n;i++) cells.push_back({x0+i%cols*(cell+gap),y0+i/cols*(cell+gap),cell,cell});
  int sel=0, chosen=-1; bool done=false; beginScreenFx();
  while(!done){
    if (!beginUiFrame()) break;
    SDL_Event e; navRepeat();
    while(pollUiEvent(e)){ pumpStick(e);
      int tx=0,ty=0;
      if(touchFeed(e,&tx,&ty)==TOUCH_TAP){
        if(ty<ui::TOP-8) done=true;
        for(int i=0;i<n;i++) if(ui::Contains(cells[i],(float)tx,(float)ty)){ sel=chosen=i; done=true; }
        continue;
      }
      if(e.type!=SDL_CONTROLLERBUTTONDOWN) continue;
      switch(e.cbutton.button){
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: sel=(sel+1)%n; break;
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  sel=(sel+n-1)%n; break;
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN:  sel=ui::Nearest(cells,sel,2); break;
        case SDL_CONTROLLER_BUTTON_DPAD_UP:    sel=ui::Nearest(cells,sel,-2); break;
        case BTN_CONFIRM: chosen=sel; done=true; break;
        case BTN_CANCEL:  done=true; break;
      }
    }
    drawPageFrame(uiText("Choose an icon"), g.title);
    for(int i=0;i<n;i++){
      if(i==sel) ui::Ring(cells[i],16);
      ui::Round(cells[i],16,ui::TILE);
      if(tex[i]) ui::Picture(tex[i],cells[i],16,true);
      else ui::Line(cells[i],"?",32,ui::SOFT,0);
    }
    drawFooterHints({{"A","Use icon"},{"B","Back"}});
    drawFadeIn(); presentUi(); waitForNextFrame();
  }
  for(auto t:tex) if(t) SDL_DestroyTexture(t);
  if(chosen>=0 && chosen<n){ snprintf(outPath,outSize,"%s",paths[chosen].c_str()); return true; }
  return false;
}

static void forwarderWizard(Game &g) {
  char name[256]; snprintf(name,sizeof(name),"%s",g.title.c_str());
  char icon[300]={0};
  SDL_Texture *iconTex=nullptr;
  for(const std::string &candidate:coverCandidatePaths(g)) if((iconTex=takeTexture(ui::HomeMenuIcon(candidate)))){
    snprintf(icon,sizeof(icon),"%s",candidate.c_str());
    break;
  }

  const SDL_FRect iconPanel{ui::Margin(),ui::TOP,g_launcherPortrait?SW-ui::Margin()*2:300,300};
  const SDL_FRect content=contentPanel(iconPanel);
  const std::vector<SDL_FRect> rects={iconPanel,{content.x,content.y,content.w,92},{content.x,content.y+110,content.w,84}};
  int sel=0; bool done=false; beginScreenFx();              // 0 icon, 1 name, 2 create
  const PageScope page([&]{
    drawPageFrame(uiText("Create HOME shortcut"), g.title);
    ui::Panel(rects[0],sel==0);
    const SDL_FRect picture{iconPanel.x+(iconPanel.w-260)/2,iconPanel.y+20,260,260};
    ui::Round(picture,14,ui::FAINT);
    if(iconTex) ui::Picture(iconTex,picture,14,true);
    else ui::Line(picture,tr("Icon"),22,ui::SOFT,0);
    ui::Panel(rects[1],sel==1);
    ui::Line({rects[1].x+28,rects[1].y+14,rects[1].w-90,24},tr("Name"),17,ui::SOFT);
    ui::Line({rects[1].x+28,rects[1].y+40,rects[1].w-90,36},name,23,ui::INK,-1,sel==1,true);
    ui::Symbol(ui::Icon::Edit,rects[1].x+rects[1].w-36,rects[1].y+rects[1].h/2,28,ui::SOFT);
    ui::Button(rects[2],tr("Create shortcut"),sel==2,ui::INK,ui::Icon::Home);
  });

  auto edit=[&](const char *hdr, char *buf, size_t sz){ char b[256]; if(promptText(hdr, buf, b, sizeof(b)) && b[0]) snprintf(buf,sz,"%.*s",(int)sz-1,b); };
  auto build=[&](){
    if(!icon[0]){ toastStatic("Pick an icon first"); return; }
    char err[256]={0};
    bool ok=false;
    runBusyTask("Creating HOME shortcut",g.title,[&]{ ok=forwarder_create(g.key,name,icon,err,sizeof(err)); });
    if(ok){ toastStatic("HOME shortcut installed"); done=true; }
    else modalMessage("Shortcut failed", { uiText(err[0]?err:"Unknown error"), "", uiText("A HOME forwarder needs sigpatches on your CFW.") });
  };
  auto activate=[&](){
    if(sel==0){ char p[300]; if(pickIcon(g,p,sizeof(p))){ snprintf(icon,sizeof(icon),"%s",p); if(iconTex)SDL_DestroyTexture(iconTex); iconTex=takeTexture(ui::HomeMenuIcon(icon)); } beginScreenFx(); }
    else if(sel==1) edit("Shortcut name", name, sizeof(name));
    else build();
  };

  while(!done){
    if (!beginUiFrame()) break;
    SDL_Event e; navRepeat();
    while(!done&&pollUiEvent(e)){
      pumpStick(e);
      int tx=0,ty=0;
      if(touchFeed(e,&tx,&ty)==TOUCH_TAP){
        if(ty<ui::TOP-8) done=true;
        for(int index=0;index<(int)rects.size();index++)
          if(ui::Contains(rects[index],(float)tx,(float)ty)){ sel=index; activate(); break; }
        continue;
      }
      if(e.type!=SDL_CONTROLLERBUTTONDOWN) continue;
      switch(e.cbutton.button){
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  sel=0; break;                 // icon is on the left
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: if(sel==0) sel=1; break;      // back to the fields
        case SDL_CONTROLLER_BUTTON_DPAD_UP:    sel=(sel+2)%3; break;
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN:  sel=(sel+1)%3; break;
        case BTN_CONFIRM: activate(); break;
        case BTN_CANCEL:  done=true; break;
      }
    }
    g_page();
    drawFooterHints({{"A",sel==2?"Create shortcut":"Edit"},{"B","Back"}});
    drawFadeIn(); presentUi(); waitForNextFrame();
  }
  if(iconTex) SDL_DestroyTexture(iconTex);
}
#else
static void forwarderWizard(Game &game) {
  modalMessage("Shortcut unavailable",{game.title,"",uiText("HOME menu shortcuts are not available on the Switch 2.")});
}
#endif

// The picture of a game's card: its background, or else its cover out of focus.
static ui::Card gameCard(Game &game){
  g_cover_budget=std::max(g_cover_budget,2);
  ensureCover(game,true);
  queueCoverDecode(game,true,true);
  if(game.background) game.backgroundUse=++g_coverUseSerial;
  for(SDL_Texture *texture:{game.cover,game.background}) if(texture){
    SDL_SetTextureAlphaMod(texture,255); SDL_SetTextureColorMod(texture,255,255,255);
  }
  ui::Card card;
  card.background=game.background;
  card.cover=game.cover;
  card.caption="PlayStation Vita";
  card.title=game.title;
  card.detail=game.title_id;
  card.missing=tr("NO COVER");
  return card;
}
static void drawGameBadges(const Game &game,const SDL_FRect &picture,bool card);

// The large card, the tiles, and the buttons below. The last one, Delete, is on the right.
enum class GameAction { Launch, Settings, Favorite, Cover, Shortcut, Rename, Collections, ClearCache, ClearSettings, Delete };
struct GameMenuItem { GameAction action; ui::Tile tile; };
static constexpr int GAME_MENU_TILES=4;
static std::vector<GameMenuItem> gameMenuItems(const Game &game){
  const bool favorite=g_favoriteGames.count(game.key)!=0;
  const GameMenuItem shortcut{GameAction::Shortcut,{ui::Icon::Home,ui::INK,tr("Create HOME shortcut"),""}};
  const GameMenuItem collections{GameAction::Collections,{ui::Icon::Grid,ui::INK,tr("Collections"),""}};
  std::vector<GameMenuItem> items={
    {GameAction::Launch,{ui::Icon::Play,ui::INK,tr("Launch"),""}},
    {GameAction::Settings,{ui::Icon::Settings,ui::BLUE,tr("Per-game settings"),tr(game.hasCfg?"This game":"Global settings")}},
    {GameAction::Favorite,{ui::Icon::Star,ui::ORANGE,tr("Favorite"),tr(favorite?"On":"Off"),favorite}},
    {GameAction::Cover,{ui::Icon::Image,ui::VIOLET,tr("Cover settings"),""}},
    // The Switch 2 can't install shortcuts.
#ifdef __SWITCH2__
    collections,
    {GameAction::Rename,{ui::Icon::Edit,ui::INK,tr("Rename game"),""}},
    shortcut,
#else
    shortcut,
    {GameAction::Rename,{ui::Icon::Edit,ui::INK,tr("Rename game"),""}},
    collections,
#endif
    {GameAction::ClearCache,{ui::Icon::Broom,ui::INK,tr("Clear cache"),""}},
    {GameAction::ClearSettings,{ui::Icon::Reset,ui::INK,tr("Clear per-game settings"),""}},
    {GameAction::Delete,{ui::Icon::Delete,ui::RED,tr("Delete game"),""}}};
  items[GAME_MENU_TILES].tile.color=ui::GREEN;
  return items;
}
static std::vector<SDL_FRect> gameMenuRects(const std::vector<GameMenuItem> &items,int selection){
  constexpr float gap=18,pillGap=12,pillHeight=60;
  const float left=ui::Margin(),width=SW-left*2;
  const size_t first=GAME_MENU_TILES+1;
  std::vector<float> pills;
  for(size_t index=first;index<items.size();index++) pills.push_back(ui::PillWidth(items[index].tile.label));
  std::vector<SDL_FRect> rects;
  if(g_launcherPortrait){
    const float tileWidth=(width-gap)/2,tileHeight=150;
    std::vector<SDL_FRect> row;
    float x=left,y=0;
    for(float pill:pills){
      if(x>left&&x+pill>left+width){ x=left; y+=pillHeight+pillGap; }
      row.push_back({x,y,pill,pillHeight});
      x+=pill+pillGap;
    }
    row.back().x=left+width-row.back().w;
    const float below=gap+tileHeight*2+gap+20+y+pillHeight;
    const SDL_FRect card{left,ui::TOP,width,std::min(500.f,pageBottom()-ui::TOP-below)};
    rects.push_back(card);
    for(int index=0;index<GAME_MENU_TILES;index++)
      rects.push_back({left+index%2*(tileWidth+gap),card.y+card.h+gap+index/2*(tileHeight+gap),tileWidth,tileHeight});
    for(SDL_FRect &pill:row){ pill.y+=card.y+card.h+gap+tileHeight*2+gap+20; rects.push_back(pill); }
    return rects;
  }
  constexpr float large=580,height=452;
  const float tileWidth=(width-large-gap*2)/2,tileHeight=(height-gap)/2;
  rects.push_back({left,ui::TOP,large,height});
  for(int index=0;index<GAME_MENU_TILES;index++)
    rects.push_back({left+large+gap+index%2*(tileWidth+gap),ui::TOP+index/2*(tileHeight+gap),tileWidth,tileHeight});
  // Labels that don't fit are only shown on the selected button. Delete keeps its label the longest.
  float total=-pillGap,widest=0;
  for(float pill:pills) total+=pill+pillGap;
  const size_t count=pills.size();
  for(size_t step=1;step<=count&&total+widest>width;step++){
    const size_t index=(count*2-1-step)%count;
    widest=std::max(widest,pills[index]-pillHeight);
    total-=pills[index]-pillHeight;
    if((int)(first+index)!=selection) pills[index]=pillHeight;
  }
  float x=left;
  for(size_t index=0;index<count;index++){
    rects.push_back({index+1==count?left+width-pills[index]:x,ui::TOP+height+20,pills[index],pillHeight});
    x+=pills[index]+pillGap;
  }
  return rects;
}
static void drawGameMenu(Game &game,int selection){
  const auto items=gameMenuItems(game);
  const auto rects=gameMenuRects(items,selection);
  drawPageFrame(game.title,uiText("Game menu"));
  ui::Card card=gameCard(game);
  card.action=tr("Launch");
  drawGameBadges(game,ui::DrawCard(rects[0],card,selection==0),true);
  for(int index=1;index<(int)items.size();index++){
    if(index<=GAME_MENU_TILES) ui::DrawTile(rects[index],items[index].tile,selection==index);
    else ui::DrawPill(rects[index],items[index].tile,selection==index);
  }
}
static std::vector<std::string> cacheFolders(const Game &game){
  std::vector<std::string> folders;
  for(const char *folder:{"cache/shaders/",
#ifdef __SWITCH2__
                          "cache/shaders-nx2/","cache/shaders-drako3d/",
#else
                          "cache/shaders-deko3d/",
#endif
                          "cache/shaderlog/","shaderlog/"})
    folders.push_back(std::string(DATA_DIR)+"/"+folder+game.title_id);
  return folders;
}

// The game with its updates, add-ons and caches. Save data and the license stay.
static bool deleteGame(const Game &game){
  const std::string ux0="sdmc:/switch/vita3k/vita/ux0/";
  std::vector<std::string> folders=cacheFolders(game);
  folders.insert(folders.end(),{game.path,ux0+"patch/"+game.title_id});
  bool shared=false;   // its add-ons, with another game
  runBusyTask("Deleting...",game.title,[&]{
    shared=std::any_of(g_games.begin(),g_games.end(),[&](const Game &other){
      return other.key!=game.key&&sfoString(other.path+"/sce_sys/param.sfo","INSTALL_DIR_ADDCONT")==game.title_id; });
  });
  if(!shared) folders.push_back(ux0+"addcont/"+game.title_id);
  if(!deleteFolders(game.title,folders)&&regularFileExists(game.path+"/sce_sys/param.sfo")) return false;
  remove(coverPath(game).c_str());
  remove(backgroundPath(game).c_str());
  remove((std::string(GAMECFG_DIR)+"/"+game.key+".ini").c_str());
  storeRemove(g_titles,game.key.c_str()); storeSave(g_titles,TITLES_INI);
  storeRemove(g_recent,game.key.c_str()); storeSave(g_recent,RECENT_INI);
  return true;
}

static int perGameMenu(Game &g) {
  int sel=0;
  std::string gp = std::string(GAMECFG_DIR) + "/" + g.key + ".ini";
  storeLoad(g_game, gp.c_str());
  const PageScope page([&]{ drawGameMenu(g,sel); });
  beginScreenFx();
  for(;;){
    if (!beginUiFrame()) return 0;
    SDL_Event e;
    navRepeat();
    while(pollUiEvent(e)){
      pumpStick(e);
      const auto items=gameMenuItems(g);
      const auto rects=gameMenuRects(items,sel);
      int tx=0,ty=0;
      if(touchFeed(e,&tx,&ty)==TOUCH_TAP){
        if(ty<ui::TOP-8) return 0;
        for(int i=0;i<(int)rects.size();i++) if(ui::Contains(rects[i],(float)tx,(float)ty)){
          sel=i;
          SDL_Event a; memset(&a,0,sizeof(a)); a.type=SDL_CONTROLLERBUTTONDOWN; a.cbutton.button=BTN_CONFIRM; SDL_PushEvent(&a);
          break;
        }
        continue;
      }
      if(e.type!=SDL_CONTROLLERBUTTONDOWN) continue;
      switch(e.cbutton.button){
        case SDL_CONTROLLER_BUTTON_DPAD_UP: sel=ui::Nearest(rects,sel,-2); break;
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN: sel=ui::Nearest(rects,sel,2); break;
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT: sel=ui::Nearest(rects,sel,-1); break;
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: sel=ui::Nearest(rects,sel,1); break;
        case BTN_CANCEL: return 0;
        case BTN_CONFIRM:
          switch(items[sel].action){
            case GameAction::Launch: return 1;
            case GameAction::Settings:
              g_active=&g_game;
              runSettingsRoot(g.title.c_str());
              g_active=&g_global;
              if(g_game.kv.empty()) remove(gp.c_str());
              else { mkdir(GAMECFG_DIR,0777); storeSave(g_game,gp.c_str()); }
              g.hasCfg = !g_game.kv.empty();
              break;
            case GameAction::Rename: {
              char buf[128];
              if(promptText("Rename game", g.title.c_str(), buf, sizeof(buf))){
                g.title = buf;
                storeSet(g_titles, g.key.c_str(), buf);
                storeSave(g_titles, TITLES_INI);
              }
              break;
            }
            case GameAction::Cover: coverSettings(g); break;
            case GameAction::Favorite:
              if(!g_favoriteGames.erase(g.key))g_favoriteGames.insert(g.key);
              saveLibraryOrganization();
              rebuildVisibleGames();
              break;
            case GameAction::Collections: editGameCollections(g); break;
            case GameAction::Shortcut: forwarderWizard(g); break;
            case GameAction::ClearCache:
              if(confirmBox("Clear cache?", { g.title, "", uiText("Deletes compiled shaders and shader logs."), uiText("Save data and game files are not changed.") })){
                if(deleteFolders(g.title,cacheFolders(g))) toastStatic("Cache cleared");
              }
              break;
            case GameAction::ClearSettings:
              if(confirmBoxStatic("Clear game settings?",{"This game's settings return to the global settings."},"Clear")){
                g_game.kv.clear(); invalidateStoreIndex(g_game); remove(gp.c_str()); g.hasCfg=false;
                toastStatic("Per-game settings cleared");
              }
              break;
            case GameAction::Delete:
              if(confirmBox("Delete game?",{g.title,"",uiText("The game, its updates and its add-ons are deleted from the SD card. Save data is kept."),
                                            uiText("This cannot be undone.")},"Delete")&&deleteGame(g)){
                toastStatic("Game deleted");
                return 2;
              }
              break;
          }
          break;
      }
    }
    g_page();
    drawFooterHints({{"A",sel==0?"Launch":"Select"},{"B","Back"}});
    drawFadeIn();
    presentUi();
    waitForNextFrame();
  }
}

static std::string libraryTabLabel(int tab){
  static const char *labels[]={"Recent","All games","Favorites"};
  return tab>=0&&tab<libraryTabCount()?uiText(labels[tab]):std::string{};
}

struct LibraryHeaderLayout {
  SDL_FRect bar;
  std::array<SDL_FRect,3> tabs;
  SDL_FRect settings;
};

static LibraryHeaderLayout libraryHeaderLayout(){
  LibraryHeaderLayout layout{};
  float x=ui::Margin()+5;
  for(int tab=0;tab<libraryTabCount();tab++){
    const float width=60+(ui::TextWidth(libraryTabLabel(tab),19)+16)*g_libraryTabOpen[tab];
    layout.tabs[tab]={x,ui::HEADER_TOP+5,width,ui::HEADER_HEIGHT-10};
    x+=width;
  }
  layout.bar={ui::Margin(),ui::HEADER_TOP,x+5-ui::Margin(),ui::HEADER_HEIGHT};
  layout.settings={SW-ui::Margin()-ui::HEADER_HEIGHT,ui::HEADER_TOP,ui::HEADER_HEIGHT,ui::HEADER_HEIGHT};
  return layout;
}

// A tab, the settings (after the tabs), or -1.
static int libraryHeaderHit(int x,int y){
  const LibraryHeaderLayout layout=libraryHeaderLayout();
  if(ui::Contains(layout.settings,(float)x,(float)y)) return libraryTabCount();
  for(size_t index=0;index<layout.tabs.size();index++)
    if(ui::Contains(layout.tabs[index],(float)x,(float)y)) return (int)index;
  return -1;
}

static void drawLibraryHeader(){
  const Uint32 now=SDL_GetTicks();
  const float dt=std::min(0.05f,(now-g_libraryAnimationTick)/1000.0f);
  g_libraryAnimationTick=now;
  for(int tab=0;tab<libraryTabCount();tab++){
    const float target=tab==libraryTabIndex()?1.0f:0.0f;
    if(!g_uiAnimations) g_libraryTabOpen[tab]=target;
    else g_libraryTabOpen[tab]+=(target-g_libraryTabOpen[tab])*(1-std::exp(-18*dt));
    if(std::fabs(target-g_libraryTabOpen[tab])<0.004f) g_libraryTabOpen[tab]=target;
    else g_redrawUntil=now+100;
  }
  const LibraryHeaderLayout layout=libraryHeaderLayout();
  ui::Round(layout.bar,ui::HEADER_HEIGHT/2,ui::TILE);
  static const ui::Icon icons[]={ui::Icon::Clock,ui::Icon::Grid,ui::Icon::Star};
  for(int tab=0;tab<libraryTabCount();tab++){
    const SDL_FRect &rect=layout.tabs[tab];
    const bool selected=tab==libraryTabIndex();
    if(selected) ui::Round(rect,rect.h/2,ui::INK);
    const SDL_Color color=selected?ui::ON_INK:ui::SOFT;
    ui::Symbol(icons[tab],rect.x+30,rect.y+rect.h/2,28,color);
    if(rect.w<62) continue;
    const std::string label=libraryTabLabel(tab);
    const ui::Clip clip({rect.x+52,rect.y,rect.w-60,rect.h});
    ui::Line({rect.x+52,rect.y,ui::TextWidth(label,19)+2,rect.h},label,19,color);
  }
  ui::Panel(layout.settings,g_settingsFocused);
  ui::Symbol(ui::Icon::Settings,layout.settings.x+26,layout.settings.y+26,30,ui::INK);
}

// Covers and the wide cards of games that only have an icon, each on pages of their own.
static ui::Grid g_libraryGrid;
static void layoutLibraryGrid(){
  std::vector<bool> wide;
  wide.reserve(g_visibleGames.size());
  for(const Game *game:g_visibleGames) wide.push_back(!game->hasCover);
  const float top=ui::TOP+6,title=g_showGameTitles?28:0;
  const SDL_FRect area{ui::Margin(),top,SW-ui::Margin()*2,pageBottom()+10-top};
  int columns=g_gridColumns,rows=g_gridRows;
  if(g_launcherPortrait){
    // As many covers on an upright page, in the arrangement that shows them largest.
    const int capacity=columns*rows;
    float best=0;
    for(int candidate=1;candidate<=capacity;candidate++){
      const int needed=(capacity+candidate-1)/candidate;
      const float height=std::min((area.h-(needed-1)*16)/needed-title,(area.w-(candidate-1)*28)/candidate*3/2);
      if(height>best){ best=height; columns=candidate; rows=needed; }
    }
  }
  g_libraryGrid.Layout(area,wide,columns,rows,title);
}

// The recent games are shown by five: one large, and four on wide cards beside it, or below it on an upright page.
static constexpr int RECENT_PAGE=5;
static constexpr float RECENT_TOP=118,RECENT_GAP=18,RECENT_HEIGHT=460;
static SDL_FRect recentRect(int slot){
  const float title=g_showGameTitles?27:0,left=ui::Margin(),width=SW-left*2;
  const int column=(slot-1)%2,row=(slot-1)/2;
  if(g_launcherPortrait){
    if(slot==0) return {left,RECENT_TOP,width,RECENT_HEIGHT};
    const float cardWidth=(width-RECENT_GAP)/2,cardHeight=std::floor(cardWidth*3/4);
    return {left+column*(cardWidth+RECENT_GAP),RECENT_TOP+RECENT_HEIGHT+RECENT_GAP+row*(cardHeight+title+RECENT_GAP),cardWidth,cardHeight};
  }
  const float pitch=(RECENT_HEIGHT+RECENT_GAP)/2,cardHeight=std::floor(pitch-RECENT_GAP-title),cardWidth=std::floor(cardHeight*4/3);
  const float cards=cardWidth*2+RECENT_GAP;
  if(slot==0) return {left,RECENT_TOP,width-cards-RECENT_GAP,RECENT_HEIGHT};
  return {left+width-cards+column*(cardWidth+RECENT_GAP),RECENT_TOP+row*pitch,cardWidth,cardHeight};
}
static int recentMove(int selection,int direction){
  const int count=(int)g_visibleGames.size(),first=selection/RECENT_PAGE*RECENT_PAGE;
  // Nothing is beside the large card of an upright page.
  if(g_launcherPortrait&&std::abs(direction)==1) return std::clamp(selection+direction,0,count-1);
  std::vector<SDL_FRect> rects;
  for(int index=first;index<std::min(count,first+RECENT_PAGE);index++) rects.push_back(recentRect(index-first));
  const int next=first+ui::Nearest(rects,selection-first,direction);
  if(next==selection&&direction==1&&first+RECENT_PAGE<count) return first+RECENT_PAGE;
  if(next==selection&&direction==-1&&first) return first-RECENT_PAGE+2;
  return next;
}

static int gridHitTest(int px,int py,int selection){
  const bool recent=g_libraryView==LibraryView::Recent;
  const int count=(int)g_visibleGames.size(),start=selection/RECENT_PAGE*RECENT_PAGE;
  const auto [first,last]=recent?std::pair{start,std::min(count,start+RECENT_PAGE)}:g_libraryGrid.PageRange(selection);
  for(int index=first;index<last;index++){
    SDL_FRect rect=recent?recentRect(index-first):g_libraryGrid.Cells()[index].rect;
    if(g_showGameTitles&&!(recent&&index==first)) rect.h+=27;
    if(ui::Contains(rect,(float)px,(float)py)) return index;
  }
  return -1;
}

static void drawStar(float x,float y,float size,SDL_Color color){
  SDL_Vertex vertices[30];
  for(int i=0;i<10;i++){
    const auto point=[&](int index){
      const float radius=size/2*(index%2?0.45f:1.f),angle=index*6.2831853f/10-1.5707963f;
      return SDL_FPoint{x+std::cos(angle)*radius,y+std::sin(angle)*radius};
    };
    vertices[i*3]={{x,y},color,{0,0}};
    vertices[i*3+1]={point(i),color,{0,0}};
    vertices[i*3+2]={point(i+1),color,{0,0}};
  }
  SDL_RenderGeometry(g_ren,nullptr,vertices,30,nullptr,0);
}

static void drawGameBadges(const Game &game,const SDL_FRect &picture,bool card){
  constexpr SDL_Color back{8,14,26,225};
  const float inset=card?18:picture.w<110?6:10,size=picture.w<110?24:30;
  if(g_showRegionFlags&&game.region>0&&g_flag[game.region]){
    const float width=std::min(36.f,picture.w*.26f);
    const SDL_FRect flag{picture.x+inset,picture.y+inset,width,width*2/3};
    SDL_RenderCopyF(g_ren,g_flag[game.region],nullptr,&flag);
  }
  const float right=picture.x+picture.w-size-inset,bottom=picture.y+picture.h-size-inset;
  if(g_showCompatBadges&&compatdb_loaded()){
    const int state=compatdb_state(game.title_id);
    if(state!=COMPAT_UNKNOWN){
      unsigned char rgb[3];compatdb_state_color(state,rgb);
      const float dot=size*.5f;
      ui::Round({picture.x+inset,bottom,size,size},size/2,back);
      ui::Round({picture.x+inset+(size-dot)/2,bottom+(size-dot)/2,dot,dot},dot/2,{rgb[0],rgb[1],rgb[2],255});
    }
  }
  if(card) return;
  if(g_showCustomSettingsBadges&&game.hasCfg){
    ui::Round({right,picture.y+inset,size,size},size/2,back);
    ui::Symbol(ui::Icon::Settings,right+size/2,picture.y+inset+size/2,size*.73f,ui::INK);
  }
  if(g_favoriteGames.count(game.key)){
    ui::Round({right,bottom,size,size},size/2,back);
    drawStar(right+size/2,bottom+size/2,size*.6f,ui::ORANGE);
  }
}

// A cover that fills its place, or a picture of another shape whole on a wide card.
static void drawLibraryCover(Game &game,const SDL_FRect &rect,bool selected){
  const float radius=rect.w<110?10:14;
  constexpr SDL_Color empty{22,32,52,255};
  ensureCover(game,true);
  if(selected) ui::Ring(rect,radius);
  ui::Round(rect,radius,empty);
  if(game.cover){
    SDL_SetTextureAlphaMod(game.cover,255);
    SDL_SetTextureColorMod(game.cover,255,255,255);
    if(rect.w>rect.h) ui::Framed(game.cover,rect,radius,std::round(rect.h*.07f));
    else ui::Picture(game.cover,rect,radius,false);
    const Uint32 elapsed=SDL_GetTicks()-game.coverAt;
    if(g_uiAnimations&&elapsed<180){
      ui::Round(rect,radius,{empty.r,empty.g,empty.b,(Uint8)(255-255*elapsed/180)});
      g_redrawUntil=SDL_GetTicks()+100;
    }
  } else ui::Wrapped(rect.x+10,rect.y+rect.h/2-ui::LineHeight(17),rect.w-20,tr("NO COVER"),17,2,ui::SOFT,0);
  drawGameBadges(game,rect,false);
}

static SDL_FRect libraryEmptyActionRect(){ return {SW/2-150.f,SH/2+46.f,300,56}; }

static void drawLibraryEmpty(){
  if(!g_libraryEmptyShown&&(!g_libraryScan.finalized)) return;
  g_libraryEmptyShown=true;
  const char *title=g_libraryView==LibraryView::Recent?"Nothing played yet":
      g_libraryView==LibraryView::Favorites?"No favorites yet":"No games found";
  const char *description=g_libraryView==LibraryView::Recent?"Games you launch appear here, most recent first.":
      g_libraryView==LibraryView::Favorites?"Mark games as favorites from their game menu.":
      "Install Vita games from Library & storage in Settings.";
  const float width=SW-ui::Margin()*2;
  ui::Line({ui::Margin(),SH/2-90.f,width,44},tr(title),32,ui::INK,0,false,true);
  ui::Wrapped(ui::Margin(),SH/2-36.f,width,tr(description),20,2,ui::SOFT,0);
  const SDL_FRect action=libraryEmptyActionRect();
  ui::Panel(action,!g_settingsFocused);
  ui::Line(action,tr(g_libraryView==LibraryView::All?"Settings":"All games"),20,ui::INK,0);
}

static void drawCoverTitle(const Game &game,const SDL_FRect &rect,bool current){
  if(g_showGameTitles)
    ui::Line({rect.x-4,rect.y+rect.h+4,rect.w+8,24},game.title,rect.w>rect.h?17:16,current?ui::INK:ui::SOFT,0,current);
}

static void drawRecent(int selection){
  const int count=(int)g_visibleGames.size(),first=selection/RECENT_PAGE*RECENT_PAGE;
  for(int index=first;index<std::min(count,first+RECENT_PAGE);index++){
    Game &game=*visibleGame(index);
    const SDL_FRect rect=recentRect(index-first);
    const bool current=index==selection&&!g_settingsFocused;
    if(index==first){
      drawGameBadges(game,ui::DrawCard(rect,gameCard(game),current),true);
      continue;
    }
    drawLibraryCover(game,rect,current);
    drawCoverTitle(game,rect,current);
  }
  const int pages=(count+RECENT_PAGE-1)/RECENT_PAGE;
  const SDL_FRect last=recentRect(RECENT_PAGE-1);
  const float y=g_launcherPortrait?last.y+last.h+(g_showGameTitles?27:0)+14:RECENT_TOP+RECENT_HEIGHT+24;
  for(int page=0;pages>1&&page<pages;page++)
    ui::Round({SW/2-pages*9.f+page*18,y,10,10},5,page==selection/RECENT_PAGE?ui::INK:SDL_Color{180,197,216,90});
  for(int index=first+RECENT_PAGE;index<std::min(count,first+RECENT_PAGE*2);index++) ensureCover(*visibleGame(index));
}

// The library, without its hints.
static void drawLibrary(int selection){
  g_cover_budget=COVER_REQUEST_BUDGET;
  Game *selected=visibleGame(selection);
  g_backgroundTarget=selected?selected->key:std::string{};
  clearUiBackground();
  if(g_launcherTheme==LauncherTheme::Classic){
    for(int direction:{-1,1}) if(Game *neighbor=visibleGame(selection+direction))
      queueCoverDecode(*neighbor,false,true);
  }
  if(selected) ensureCover(*selected,true);
  const int count=(int)g_visibleGames.size();
  if(count) g_libraryEmptyShown=false;
  drawLibraryHeader();
  if(!count) drawLibraryEmpty();
  else if(g_libraryView==LibraryView::Recent) drawRecent(selection);
  else {
    layoutLibraryGrid();
    const auto [first,last]=g_libraryGrid.PageRange(selection);
    for(int index=first;index<last;index++){
      Game &game=*visibleGame(index);
      const SDL_FRect &rect=g_libraryGrid.Cells()[index].rect;
      const bool current=index==selection&&!g_settingsFocused;
      drawLibraryCover(game,rect,current);
      drawCoverTitle(game,rect,current);
    }
    if(last<count) for(int index=last,end=g_libraryGrid.PageRange(last).second;index<end;index++) ensureCover(*visibleGame(index));
  }
  drawUpdateNotification();
}

static void renderGrid(int selection){
  drawLibrary(selection);
  if(g_settingsFocused) drawFooterHints({{"A","Open"},{"B","Back"}});
  else if(g_visibleGames.empty()) drawFooterHints({{"A","Open"},{"+","Settings"},{"B","Quit"}});
#ifdef __SWITCH2__
  else drawFooterHints({{"A","Launch"},{"Y","Game menu"},{"-","GameShare"},{"+","Settings"},{"B","Quit"}});
#else
  else drawFooterHints({{"A","Launch"},{"Y","Game menu"},{"+","Settings"},{"B","Quit"}});
#endif
  drawFadeIn();
  presentUi();
}

// The firmware's files: downloaded, or copied from elsewhere. The emulator installs them.
static void firmwareSetupFlow() {
  enum Item { State, Copied, Download, Browse };
  std::vector<Item> items;
  std::vector<std::string> missing;
  bool installed=false;
  const auto look=[&]{
    installed=firmware_is_installed();
    firmware_local_files_present(&missing);
    items={State};
    if(missing.size()<std::size(FIRMWARE_PUP_NAMES)) items.push_back(Copied);
    items.insert(items.end(),{Download,Browse});
  };
  look();
  int sel=1;
  const SettingsPage open;
  const auto row=[&](int index){
    ui::Row item;
    switch(items[index]){
      case State:
        item.label=tr("PS Vita firmware");
        item.value=tr(installed?"Installed":"Not installed");
        item.valueColor=installed?ui::GOOD:ui::WARNING;
        break;
      case Copied:
        item.label=tr("Install the copied files");
        item.icon=ui::Icon::Check;
        item.value=std::to_string(std::size(FIRMWARE_PUP_NAMES)-missing.size())+" / "+std::to_string(std::size(FIRMWARE_PUP_NAMES));
        break;
      case Download:
        item.label=tr("Download and install");
        item.icon=ui::Icon::Network;
        item.value="350 MB";
        break;
      case Browse:
        item.label=tr("Install from a file");
        item.icon=ui::Icon::Folder;
        item.kind=ui::Row::Opens;
        break;
    }
    return item;
  };
  ui::List list;
  const PageScope page([&]{
    const SDL_FRect panel=drawPageFrame(uiText("PS Vita firmware"));
    list.Layout({panel.x,panel.y,panel.w,panel.h-150},(int)items.size(),{{0,""},{1,""}});
    drawRows(list,sel,row);
    const SDL_FRect &rows=list.PanelRect();
    ui::Wrapped(rows.x+30,rows.y+rows.h+18,rows.w-60,
      tr("Games need the PS Vita's system software for fonts, videos and system dialogs. The launcher downloads its three files from Sony's update server, or installs your own PUP files from the SD card, a USB drive or the network."),
      18,5,ui::SOFT);
  });
  beginScreenFx();

  auto doDownload = [&]() -> bool {
    if(!g_networkReady){
      modalMessageStatic("Network unavailable",{"Firmware download needs an initialized network connection.",
        "Use Library & storage > File manager instead."});return false;
    }
    FirmwareProgress progress;
    const char *failure=nullptr;
    Uint32 measured=SDL_GetTicks();
    std::uint64_t before=0;
    double speed=0;
    runTask([&]{ failure=firmware_download(progress); },&progress.cancel,[&]{
      static const char *names[]={"pre-install firmware","firmware","firmware system data / font"};
      const int file=progress.file;
      const std::uint64_t done=progress.done,total=progress.total;
      const Uint32 now=SDL_GetTicks();
      if(now-measured>=1000){
        speed=done>before?(done-before)/1048.576/(now-measured):0;
        measured=now;
        before=done;
      }
      char amount[96];
      snprintf(amount,sizeof(amount),"%.0f / %.0f MB  -  %.1f MB/s",done/1048576.0,total/1048576.0,speed);
      return TaskView{uiText("Downloading..."),uiText(names[file])+"  ("+std::to_string(file+1)+"/3)",total?(double)done/total:0.0,amount};
    });
    if(progress.cancel) return false;
    if(!failure) return requestInstall({});
    modalMessage("Firmware download failed", {
      uiText(failure),
      "",
      uiText("Make sure the console is online and DNS is reachable."),
      uiText("Try again, or copy the PUP files from SD, USB, or SMB instead.") });
    return false;
  };
  auto doImport = [&]() -> bool {
    const bool ready=runFileManager();
    look();
    sel=std::min(sel,(int)items.size()-1);
    beginScreenFx();
    return ready;
  };
  auto doLocal = [&]() -> bool {
    if(firmware_local_files_present(&missing)) return requestInstall({});
    std::vector<std::string> lines = {
      uiText("Copy the PS Vita firmware PUP files into:"),
      "sdmc:/switch/vita3k/install/",
      "",
      uiText("Missing or invalid:") };
    for(auto &m : missing) lines.push_back("   " + m);
    modalMessage("Firmware files not found", lines);
    return false;
  };

  for (;;) {
    if (!beginUiFrame()||railLeaving()) return;
    SDL_Event e;
    navRepeat();
    while (pollUiEvent(e)) {
      const RowInput input=rowInput(e,list,(int)items.size(),sel,row);
      if(input.kind==RowInput::Back) return;
      if(input.kind!=RowInput::Choose||items[sel]==State) continue;
      if(items[sel]==Download?doDownload():items[sel]==Browse?doImport():doLocal()) return;
      if(railLeaving()) return;
    }
    g_page();
    drawPageHints({{"A","Select"},{"B","Back"}});
    drawFadeIn();
    presentUi();
    waitForNextFrame();
  }
}

static constexpr char SETUP_DONE_KEY[]="Wrapper/SetupDone";

// What a new installation needs. It opens at every start until it was closed once, and stays in Library & storage.
static void setupScreen(){
  enum Step { Firmware, Games, Compatibility, Modules, Library };
  const int count=g_rail?Library:Library+1;
  bool firmware=false;
  int modules=0;
  const auto look=[&]{
    firmware=firmware_is_installed();
    modules_refresh();
    modules=0;
    for(int index=0;index<modules_count();index++) if(modules_installed(index)) modules++;
  };
  look();
  const auto step=[](ui::Icon icon,const char *label,const char *detail,const std::string &value={},SDL_Color color=ui::SOFT){
    ui::Row item;
    item.kind=ui::Row::Opens;
    item.icon=icon;
    item.label=tr(label);
    item.detail=tr(detail);
    item.value=value;
    item.valueColor=color;
    return item;
  };
  const auto row=[&](int index){
    switch(index){
      case Firmware:
        return step(ui::Icon::System,"PS Vita firmware","Fonts, videos and system dialogs for your games. From Sony, as a download or as files.",
                    tr(firmware?"Installed":"Needed"),firmware?ui::GOOD:ui::WARNING);
      case Games:
        return step(ui::Icon::Download,"Install games","Packages (.pkg), archives (.vpk, .zip, .7z) and folders, from the SD card, USB or the network.",
                    g_games.empty()?tr("Optional"):std::to_string(g_games.size()),g_games.empty()?ui::SOFT:ui::GOOD);
      case Compatibility:
        return step(ui::Icon::Check,"Compatibility database","Shows in the library how well each game runs.",
                    tr(compatdb_loaded()?"Done":"Optional"),compatdb_loaded()?ui::GOOD:ui::SOFT);
      case Modules:
        return step(ui::Icon::Wrench,"Homebrew modules","The shader compiler and plugins that some homebrew needs.",
                    modules?std::to_string(modules)+" / "+std::to_string(modules_count()):tr("Optional"),modules==modules_count()?ui::GOOD:ui::SOFT);
      default:
        return step(ui::Icon::Play,"Go to the library","This page stays in Settings > Library & storage.");
    }
  };
  int sel=!firmware?Firmware:g_games.empty()?Games:count-1;
  const SettingsPage open;
  ui::List list;
  const PageScope page([&]{
    list.Layout(drawPageFrame(uiText("First steps")),count,count>Library?std::vector<ui::List::Group>{{0,""},{Library,""}}:std::vector<ui::List::Group>{},
                g_rail!=nullptr,74);
    drawRows(list,sel,row);
  });
  beginScreenFx();
  for(bool finished=false;!finished;){
    if(!beginUiFrame()||railLeaving()) return;
    SDL_Event event;
    navRepeat();
    while(!finished&&pollUiEvent(event)){
      const RowInput input=rowInput(event,list,count,sel,row);
      if(input.kind==RowInput::Back||(input.kind==RowInput::Choose&&sel==Library)){ finished=true; continue; }
      if(input.kind!=RowInput::Choose) continue;
      switch(sel){
        case Firmware: firmwareSetupFlow(); break;
        case Games: runFileManager(); break;
        case Compatibility: downloadCompatibilityDatabase(); break;
        case Modules: homebrewModulesScreen(); break;
      }
      // (the emulator's installer comes back to this page)
      if(g_pendingInstall||railLeaving()) return;
      look();
    }
    g_page();
    drawPageHints({{"A",sel==Library?"Continue":"Open"},{"B",g_rail?"Back":"Continue"}});
    drawFadeIn();
    presentUi();
    waitForNextFrame();
  }
  storeSet(g_global,SETUP_DONE_KEY,"true");
  storeSave(g_global,LAUNCHER_INI);
}

// The emulator is copied from romfs to the SD card, where it can be started: at the first start after an update.
static bool validNro(const std::string &path, long long expectedSize) {
  struct stat fileStat{};
  if (stat(path.c_str(), &fileStat) != 0 || fileStat.st_size <= 0 ||
      (expectedSize >= 0 && fileStat.st_size != expectedSize)) return false;
  FILE *file = fopen(path.c_str(), "rb");
  if (!file) return false;
  NroStart start{};
  NroHeader header{};
  bool ok = fread(&start, 1, sizeof(start), file) == sizeof(start) &&
            fread(&header, 1, sizeof(header), file) == sizeof(header);
  fclose(file);
  if (!ok || header.magic != NROHEADER_MAGIC ||
      header.size < sizeof(start) + sizeof(header) || header.size > (u64)fileStat.st_size)
    return false;
  for (const auto &segment : header.segments)
    if (segment.file_off > header.size || segment.size > header.size - segment.file_off)
      return false;
  return true;
}

static bool readEmbeddedEmulatorHash(std::array<u8, SHA256_HASH_SIZE> &hash,
                                     std::string &text) {
  FILE *file=fopen(EMU_HASH_SRC,"rb");
  if(!file) return false;
  char buffer[128];
  const size_t size=fread(buffer,1,sizeof(buffer),file);
  const bool ok=!ferror(file) && feof(file);
  fclose(file);
  if(!ok) return false;
  std::string value=trim(std::string(buffer,size));
  if(value.size()!=SHA256_HASH_SIZE*2) return false;
  auto hex=[](char c)->int {
    if(c>='0'&&c<='9') return c-'0';
    if(c>='a'&&c<='f') return c-'a'+10;
    if(c>='A'&&c<='F') return c-'A'+10;
    return -1;
  };
  static const char digits[]="0123456789abcdef";
  text.clear(); text.reserve(SHA256_HASH_SIZE*2);
  for(size_t i=0;i<SHA256_HASH_SIZE;i++){
    int high=hex(value[i*2]),low=hex(value[i*2+1]);
    if(high<0||low<0) return false;
    hash[i]=(u8)((high<<4)|low);
    text+=digits[high]; text+=digits[low];
  }
  return true;
}

static bool ensureEmu() {
#ifdef __SWITCH2__
  std::string marker = std::string(EMU_HOST_DIR) + "/.core_build-nx2";
#else
  std::string marker = std::string(EMU_HOST_DIR) + "/.core_build";
#endif
  const std::string tmp = std::string(EMU_NRO) + ".tmp";
  const std::string old = std::string(EMU_NRO) + ".old";
  bool destinationExists=false,oldExists=false,tmpExists=false;
  if(!queryRegularFile(EMU_NRO,destinationExists) || !queryRegularFile(old,oldExists) ||
     !queryRegularFile(tmp,tmpExists)) return false;
  if (!destinationExists && oldExists) {
    if (validNro(old,-1)) {
      if(rename(old.c_str(),EMU_NRO)!=0) return false;
      destinationExists=true;
    } else if(remove(old.c_str())!=0) {
      return false;
    }
    oldExists=false;
    fsdevCommitDevice("sdmc");
  } else if (destinationExists && oldExists) {
    if (!validNro(EMU_NRO, -1) && validNro(old, -1)) {
      if (remove(EMU_NRO) != 0 || rename(old.c_str(), EMU_NRO) != 0) return false;
    } else {
      if(remove(old.c_str())!=0) return false;
    }
    fsdevCommitDevice("sdmc");
  }
  if(tmpExists && remove(tmp.c_str())!=0) return false;

  std::array<u8,SHA256_HASH_SIZE> expectedHash{};
  std::string expectedHashText;
  if(!readEmbeddedEmulatorHash(expectedHash,expectedHashText) || !recoverAtomicFile(marker)) return false;

  struct stat sourceStat{};
  if (stat(EMU_NRO_SRC, &sourceStat) != 0 || sourceStat.st_size <= 0 || !S_ISREG(sourceStat.st_mode)) return false;
  char cur[80] = {0};
  if (FILE *mf = fopen(marker.c_str(), "r")) { if (!fgets(cur, sizeof(cur), mf)) cur[0] = 0; fclose(mf); }
  struct stat destinationStat{};
  if (trim(cur) == expectedHashText && stat(EMU_NRO, &destinationStat) == 0 &&
      destinationStat.st_size == sourceStat.st_size && validNro(EMU_NRO, sourceStat.st_size))
    return true;

  FILE *in = fopen(EMU_NRO_SRC, "rb"), *out = fopen(tmp.c_str(), "wb");
  if (!in || !out) {
    if (in) fclose(in);
    if (out) fclose(out);
    remove(tmp.c_str());
    return false;
  }
  std::vector<char> buffer(1024 * 1024);
  setvbuf(in, nullptr, _IONBF, 0);
  setvbuf(out, nullptr, _IONBF, 0);
  size_t n; bool ok = true; long long written = 0; int lastPct = -1;
  Sha256Context hashContext;
  sha256ContextCreate(&hashContext);
  appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad);
  while ((n = fread(buffer.data(), 1, buffer.size(), in)) > 0) {
    if (fwrite(buffer.data(), 1, n, out) != n) { ok = false; break; }
    sha256ContextUpdate(&hashContext,buffer.data(),n);
    written += (long long)n;
    int pct = (int)((unsigned __int128)written * 100 / sourceStat.st_size);
    if (pct != lastPct) {
      if(g_directForwarderBoot){
        if(!appletMainLoop()){ok=false;break;}
      }else{
        if(!beginUiFrame()){ ok=false; break; }
        SDL_Event event; while(pollUiEvent(event)) {}
        if(g_exitRequested){ ok=false; break; }
        drawStatus(uiText("Preparing Vita3K..."),{},pct/100.0,std::to_string(pct)+"%");
        drawLauncherMark();
        presentUi();
      }
      lastPct = pct;
    }
  }
  if (ferror(in)) ok = false;
  if (fclose(in) != 0) ok = false;
  if (fflush(out) != 0 || fsync(fileno(out)) != 0) ok = false;
  if (fclose(out) != 0) ok = false;
  appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
  std::array<u8,SHA256_HASH_SIZE> actualHash{};
  sha256ContextGetHash(&hashContext,actualHash.data());
  if (!ok || stat(tmp.c_str(), &destinationStat) != 0 ||
      destinationStat.st_size != sourceStat.st_size || actualHash != expectedHash ||
      !validNro(tmp, sourceStat.st_size)) {
    remove(tmp.c_str());
    return false;
  }
  if (!replaceAtomic(EMU_NRO, tmp)) {
    remove(tmp.c_str());
    return false;
  }
  return writeAtomicText(marker, expectedHashText + "\n");
}

static bool ensureDirectory(const char *path) {
  if (mkdir(path, 0777) == 0) return true;
  if (errno != EEXIST) return false;
  struct stat st{};
  return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static void cleanupLauncher() {
#ifdef __SWITCH2__
  // (before a game starts: its process opens the Joy-Con mouse itself)
  stopJoyConMouse();
#endif
  stopGameScan();
  stopCoverDecodeWorker();
  stopStorageWorker();
  LauncherUpdate_Shutdown();
  // (before the network ends)
  Vita3KLauncher::Storage::Shutdown();
  for(auto &game:g_games)releaseGameArtwork(game);
  for (int i=1;i<4;i++) {
    if (g_flag[i]) SDL_DestroyTexture(g_flag[i]);
    g_flag[i]=nullptr;
  }
  ui::Shutdown();
  if (g_logo) SDL_DestroyTexture(g_logo);
  if (g_glowTexture) SDL_DestroyTexture(g_glowTexture);
  g_logo=nullptr; g_glowTexture=nullptr;

  if(g_ren) SDL_SetRenderTarget(g_ren,nullptr);
  if(g_uiTarget) SDL_DestroyTexture(g_uiTarget);
  g_uiTarget=nullptr;

  ui::CloseFonts();
  if (g_plReady) plExit();
  g_plReady=false;

  uiAudioShutdown();
  closeController();
  if (g_ren) SDL_DestroyRenderer(g_ren);
  if (g_win) SDL_DestroyWindow(g_win);
  g_ren=nullptr; g_win=nullptr;
  if (g_imgReady) IMG_Quit();
  if (g_ttfReady) TTF_Quit();
  if (g_sdlReady) SDL_Quit();
  g_imgReady=g_ttfReady=g_sdlReady=false;
  if (g_networkReady) griddb_global_exit();
  g_networkReady=false;
  if (g_romfsReady) romfsExit();
  g_romfsReady=false;
}

// (SDL has no message boxes on the Switch.)
static int startupFailure(const char *message) {
  cleanupLauncher();
  consoleInit(nullptr);
  printf("Vita3K could not start.\n\n%s\n\nPress A to exit.",message);
  consoleUpdate(nullptr);
  PadState pad;
  padConfigureInput(1,HidNpadStyleSet_NpadStandard);
  padInitializeDefault(&pad);
  while(appletMainLoop()){
    padUpdate(&pad);
    if(padGetButtonsDown(&pad)&HidNpadButton_A) break;
    svcSleepThread(16'000'000);
  }
  consoleExit(nullptr);
  return 0;
}

#ifndef __SWITCH2__
static bool isAppletMode(){
  const AppletType type=appletGetAppletType();
  return type!=AppletType_Application&&type!=AppletType_SystemApplication;
}

static void runAppletInstaller(){
  enum class State{Ready,Installed,Failed};
  State state=State::Ready;
  std::string error;
  const auto install=[&]{
    char message[512]{};
    bool installed=false;
    runBusyTask("Installing HOME Menu shortcut...","Please wait while the shortcut is committed safely.",
                [&]{ installed=forwarder_create_launcher("romfs:/logo.png",message,sizeof(message)); });
    error=uiText(message[0]?message:"Unknown installation error");
    state=installed?State::Installed:State::Failed;
  };
  beginScreenFx();
  const SDL_FRect box=ui::PopupRect(ui::PopupWidth(900),g_launcherPortrait?500:430);
  const SDL_FRect button{box.x+60,box.y+box.h-64-44,box.w-120,64};
  while(beginUiFrame()){
    SDL_Event event;while(pollUiEvent(event)){pumpStick(event);int x=0,y=0;
      const bool touched=touchFeed(event,&x,&y)==TOUCH_TAP&&ui::Contains(button,(float)x,(float)y);
      const bool confirm=touched||(event.type==SDL_CONTROLLERBUTTONDOWN&&event.cbutton.button==BTN_CONFIRM);
      if(confirm&&state==State::Installed) return;
      if(confirm)install();
      else if(event.type==SDL_CONTROLLERBUTTONDOWN&&event.cbutton.button==BTN_CANCEL) return;
    }
    const bool installed=state==State::Installed,failed=state==State::Failed;
    clearUiBackground();
    fillRect(0,0,SW,SH,{6,11,21,110});
    ui::Round(box,22,ui::TILE);
    ui::Round({box.x+box.w/2-38,box.y+34,76,76},38,ui::TILE_SELECTED);
    ui::Symbol(installed?ui::Icon::Check:failed?ui::Icon::Info:ui::Icon::Home,box.x+box.w/2,box.y+72,44,installed?ui::GREEN:failed?ui::RED:ui::BLUE);
    const float x=box.x+60,width=box.w-120;
    ui::Line({x,box.y+126,width,44},tr(installed?"Installed on the HOME Menu.":failed?"Installation failed":"Vita3K is running in applet mode."),27,ui::INK,0,true,true);
    if(installed) ui::Wrapped(x,box.y+182,width,tr("You can close this installer and launch Vita3K from HOME."),20,4,ui::SOFT,0);
    else if(failed) ui::Wrapped(x,box.y+182,width,error,20,5,ui::SOFT,0);
    else {
      const float height=ui::Wrapped(x,box.y+182,width,tr("Applet mode has limited memory and is not suitable for emulation."),20,3,ui::SOFT,0);
      ui::Wrapped(x,box.y+182+height,width,tr("Install a HOME Menu shortcut to use full memory and normal performance."),20,3,ui::SOFT,0);
    }
    ui::Button(button,tr(installed?"Exit":failed?"Try again":"Install to HOME Menu"),true,ui::INK,installed?ui::Icon::Exit:ui::Icon::Download);
    if(installed)drawFooterHints({{"A","Exit"}});
    else drawFooterHints({{"A",failed?"Try again":"Install"},{"B","Exit"}});
    drawFadeIn();presentUi();waitForNextFrame();
  }
}
#endif

// Closed from the HOME Menu, a program ends where it is, with settings that aren't saved yet. With the lock, appletMainLoop()
// says so and the console waits for main() to return.
struct ExitLock {
  ExitLock(){ appletLockExit(); }
  ~ExitLock(){
#ifdef __SWITCH2__
    nx2ExitReleaseLockLast();
#else
    appletUnlockExit();
#endif
  }
};

int main(int argc, char **argv){
  const ExitLock exitLock;
#ifdef __SWITCH2__
  nx2DisplayInit();
#endif
  // The core names this launcher without quotes: a path with spaces arrives in pieces.
  extern std::string g_forwarderSelfPath;
  g_forwarderSelfPath=argc?argv[0]:"";
  int next=1;
  struct stat self{};
  if(stat(g_forwarderSelfPath.c_str(),&self)!=0){
    std::string joined=g_forwarderSelfPath;
    for(int index=1;index<argc;index++){
      joined+=std::string(" ")+argv[index];
      if(stat(joined.c_str(),&self)!=0) continue;
      g_forwarderSelfPath=joined;
      next=index+1;
      break;
    }
  }
  std::string directGameArgument;   // from a HOME shortcut: -g and a title ID, or a path
  if(next<argc&&argv[next][0]&&argv[next][0]!='-') directGameArgument=argv[next];
  for(int index=next;index+1<argc;index++) if(!strcmp(argv[index],"-g")){ directGameArgument=argv[index+1]; break; }
  if(consumeFrontendRequest()) directGameArgument.clear();
  g_directForwarderBoot=!directGameArgument.empty();

  g_launcherNroPath=LauncherUpdate_ResolveLauncherPath(g_forwarderSelfPath);
  std::string updateRecoveryError;
  const bool updateRecoveryOk=LauncherUpdate_RecoverInstallation(g_launcherNroPath,updateRecoveryError);
  if(R_FAILED(romfsInit())) return startupFailure("Its files could not be read.");
  g_romfsReady=true;
  struct stat launcherStat{};
  recoverAtomicFile(LAUNCHER_INI);
  const bool firstRun=stat(LAUNCHER_INI,&launcherStat)!=0;
  storeLoad(g_global,LAUNCHER_INI);
  LauncherLocalization::SetLanguage(storeGet(g_global,"Wrapper/Language","system"));
  SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS,"1");
  SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY,"linear");
  if(SDL_Init(SDL_INIT_VIDEO|SDL_INIT_GAMECONTROLLER)!=0) return startupFailure("SDL initialization failed.");
  g_sdlReady=true;
  if(!g_directForwarderBoot) uiAudioInit();
  if(TTF_Init()!=0) return startupFailure("Font initialization failed.");
  g_ttfReady=true;
  const int imageFlags=IMG_INIT_PNG|IMG_INIT_JPG;
  if((IMG_Init(imageFlags)&imageFlags)!=imageFlags) return startupFailure("Image initialization failed.");
  g_imgReady=true;
#ifdef __SWITCH2__
  // (the Switch 2's handheld screen is 1080p as well)
  g_win=SDL_CreateWindow("Vita3K",0,0,1920,1080,SDL_WINDOW_FULLSCREEN);
#else
  // Resizable: SDL then gives it the size for the TV or for the handheld screen when the console is docked or undocked.
  const bool docked=appletGetOperationMode()==AppletOperationMode_Console;
  g_win=SDL_CreateWindow("Vita3K",0,0,docked?1920:1280,docked?1080:720,SDL_WINDOW_RESIZABLE);
#endif
  if(!g_win) return startupFailure("Could not create the launcher window.");
  g_ren=SDL_CreateRenderer(g_win,-1,SDL_RENDERER_ACCELERATED|SDL_RENDERER_PRESENTVSYNC);
  if(!g_ren) return startupFailure("Could not create the launcher renderer.");
  SDL_RendererInfo rendererInfo{};
  g_presentVsync=SDL_GetRendererInfo(g_ren,&rendererInfo)==0&&(rendererInfo.flags&SDL_RENDERER_PRESENTVSYNC)!=0;
  SDL_SetRenderDrawBlendMode(g_ren,SDL_BLENDMODE_BLEND);
  if(SDL_GetRendererOutputSize(g_ren,&SW,&SH)!=0) return startupFailure("Could not query the display size.");
  if(g_directForwarderBoot){
    SDL_SetRenderDrawColor(g_ren,0,0,0,255);
    SDL_RenderClear(g_ren);
    SDL_RenderPresent(g_ren);
  }
  g_outputW=SW;g_outputH=SH;
  if(!configureLauncherOrientation(0)) return startupFailure("Could not configure the launcher display.");
  ui::Init(g_ren);
  g_logo=takeTexture(ui::LoadPicture("romfs:/logo.png"));
  makeFlags();

  for(int i=0;i<SDL_NumJoysticks();i++) if(SDL_IsGameController(i)){ openController(i); break; }

  if(R_FAILED(plInitialize(PlServiceType_User))) return startupFailure("System font service initialization failed.");
  g_plReady=true;
  if(!loadUiFonts()) return startupFailure("Could not load the system font.");
#ifndef __SWITCH2__
  if(isAppletMode()){
    applyLauncherAppearance();
    runAppletInstaller();
    cleanupLauncher();
    return 0;
  }
#endif
  if(!g_directForwarderBoot){
    g_networkReady=griddb_global_init();
    Vita3KLauncher::Storage::SetUsbStatusCallback(storageStatusWake,nullptr);
    LauncherUpdate_SetWakeCallback(storageStatusWake,nullptr);
  }

  const char *directories[]={
    "sdmc:/switch",DATA_DIR,COVERS_DIR,GAMECFG_DIR,
    "sdmc:/switch/vita3k/vita","sdmc:/switch/vita3k/vita/ux0",APP_DIR,
    CACHE_DIR,INSTALL_DIR,EMU_HOST_DIR
  };
  for(const char *directory:directories)
    if(!ensureDirectory(directory)) return startupFailure("Could not create the Vita3K data directories.");
  shareLsfgDll();
  if(!g_directForwarderBoot){
    compatdb_load(CACHE_DIR);
    cleanInstallFolder();
  }

  storeLoad(g_titles, TITLES_INI);
  storeLoad(g_recent, RECENT_INI);
  if (firstRun) {
    g_active = &g_global;
    storeSet(g_global, "Wrapper/SteamGridDBKey", "");
    storeSet(g_global, "Wrapper/UiSounds", "true");
    storeSet(g_global, "Wrapper/Language", "system");
    storeSet(g_global, "Wrapper/Theme", "xmb");
    storeSet(g_global, "Wrapper/LauncherRotation", "0");
    storeSet(g_global, "Wrapper/GridColumns", "5");
    storeSet(g_global, "Wrapper/GridRows", "2");
    storeSet(g_global, "Wrapper/ShowGameTitles", "true");
    storeSet(g_global, "Wrapper/ShowRegionFlags", "true");
    storeSet(g_global, "Wrapper/ShowCustomSettingsBadges", "true");
    storeSet(g_global, "Wrapper/UiAnimations", "true");
    storeSet(g_global, "Wrapper/CheckUpdatesOnStartup", "true");
    storeSet(g_global, "Storage/SmbCount", "0");
    storeSet(g_global, "Browser/FavoriteCount", "0");
#ifdef __SWITCH2__
    storeSet(g_global, DRAKO3D_DEFAULT_KEY, "1");
#endif
    commitAll();
    storeSave(g_global, LAUNCHER_INI);
  } else {
    bool changed=false;
    if(storeHas(g_global,"Wrapper/LauncherPortrait")&&!storeHas(g_global,"Wrapper/LauncherRotation")){
      storeSet(g_global,"Wrapper/LauncherRotation",!strcmp(storeGet(g_global,"Wrapper/LauncherPortrait","false"),"true")?"1":"0");
      storeRemove(g_global,"Wrapper/LauncherPortrait");changed=true;
    }
#ifdef __SWITCH2__
    // Up to 1.5.3 the default was Vulkan, and was saved like a choice: Drako3D takes over once
    if(!storeHas(g_global,DRAKO3D_DEFAULT_KEY)){
      if(!strcmp(storeGet(g_global,"backend-renderer",""),"Vulkan")) storeSet(g_global,"backend-renderer","Deko3D");
      storeSet(g_global,DRAKO3D_DEFAULT_KEY,"1");changed=true;
    }
#endif
    // The network share of the first versions
    if(!storeHas(g_global,"Storage/SmbCount")){
      const std::string server=trim(storeGet(g_global,"Wrapper/SmbServer",""));
      const std::string share=trim(storeGet(g_global,"Wrapper/SmbShare",""));
      if(!server.empty()&&!share.empty()){
        storeSet(g_global,"Storage/SmbCount","1");
        storeSet(g_global,"Storage/Smb0Id","legacy");
        storeSet(g_global,"Storage/Smb0Name","Network share");
        storeSet(g_global,"Storage/Smb0Server",server.c_str());
        storeSet(g_global,"Storage/Smb0Share",share.c_str());
        storeSet(g_global,"Storage/Smb0Path",storeGet(g_global,"Wrapper/SmbPath",""));
        storeSet(g_global,"Storage/Smb0User",storeGet(g_global,"Wrapper/SmbUser",""));
        storeSet(g_global,"Storage/Smb0Password",storeGet(g_global,"Wrapper/SmbPassword",""));
        storeSet(g_global,"Storage/Smb0Domain",storeGet(g_global,"Wrapper/SmbDomain",""));
        storeSet(g_global,"Storage/Smb0AutoMount",!strcmp(storeGet(g_global,"Wrapper/SmbEnabled","false"),"true")?"true":"false");
      } else storeSet(g_global,"Storage/SmbCount","0");
      changed=true;
    }
    const char *legacySmbKeys[]={"Wrapper/SmbEnabled","Wrapper/SmbServer","Wrapper/SmbShare","Wrapper/SmbPath","Wrapper/SmbUser","Wrapper/SmbPassword","Wrapper/SmbDomain"};
    for(const char *key:legacySmbKeys)if(storeHas(g_global,key)){storeRemove(g_global,key);changed=true;}
    const struct { const char *key; const char *value; } launcherDefaults[]={
      {"Wrapper/UiSounds","true"},{"Wrapper/Language","system"},{"Wrapper/Theme","xmb"},
      {"Wrapper/LauncherRotation","0"},
      {"Wrapper/GridColumns","5"},{"Wrapper/GridRows","2"},
      {"Wrapper/ShowGameTitles","true"},{"Wrapper/ShowRegionFlags","true"},
      {"Wrapper/ShowCustomSettingsBadges","true"},{"Wrapper/UiAnimations","true"},
      {"Wrapper/CheckUpdatesOnStartup","true"},{"Browser/FavoriteCount","0"}
    };
    for(const auto &entry:launcherDefaults) if(!storeHas(g_global,entry.key)){
      storeSet(g_global,entry.key,entry.value); changed=true;
    }
    int columns=atoi(storeGet(g_global,"Wrapper/GridColumns","5"));
    int rows=atoi(storeGet(g_global,"Wrapper/GridRows","2"));
    int rotation=atoi(storeGet(g_global,"Wrapper/LauncherRotation","0"));
    if(columns<3||columns>8){ storeSet(g_global,"Wrapper/GridColumns","5"); changed=true; }
    if(rows<1||rows>3){ storeSet(g_global,"Wrapper/GridRows","2"); changed=true; }
    if(rotation<0||rotation>3){storeSet(g_global,"Wrapper/LauncherRotation","0");changed=true;}
    if(changed) storeSave(g_global,LAUNCHER_INI);
  }
  LauncherLocalization::SetLanguage(storeGet(g_global,"Wrapper/Language","system"));
  applyLauncherAppearance();
  uiAudioSetEnabled(strcmp(storeGet(g_global,"Wrapper/UiSounds","true"),"false")!=0);
  const std::string directGameKey=g_directForwarderBoot?forwarderTitleId(directGameArgument):std::string{};
  if(g_directForwarderBoot&&directGameKey.empty()){
    modalMessageStatic("Game not found",{
      "The shortcut does not point to an installed Vita title.",
      "Reinstall the game or recreate the HOME shortcut."});
    cleanupLauncher();
    return 1;
  }
  if(!g_directForwarderBoot){
    startCoverDecodeWorker();
    startStorageWorker();
  }
  if(!updateRecoveryOk) modalMessage("Update recovery failed",{uiText(updateRecoveryError.c_str()),uiText("The installed launcher was left unchanged where possible.")});
  if(storeHas(g_global,UPDATE_ERROR_KEY)){
    modalMessage("Update failed",{uiText(storeGet(g_global,UPDATE_ERROR_KEY,""))});
    storeRemove(g_global,UPDATE_ERROR_KEY);
    storeSave(g_global,LAUNCHER_INI);
  }
  loadLibraryOrganization();
  if(!g_directForwarderBoot) startGameScan();

  int sel=0;
  bool keepLibrarySelection=false;
  bool running=true, launch=false;
  std::string launchKey;   // the title ID of the game to start

  if(!directGameKey.empty()){
    recordPlayed(directGameKey);
    launchKey=directGameKey;
    launch=true;
    running=false;
  }
  if(!launch&&g_networkReady&&strcmp(storeGet(g_global,"Wrapper/CheckUpdatesOnStartup","true"),"false")!=0)
    LauncherUpdate_StartCheck(installedReleaseTag());

#ifndef __SWITCH2__
  // Shown once, after an update or a new install.
  if(!launch && strcmp(storeGet(g_global,"Wrapper/VistaOfferShown","0"),"1")!=0){
    storeSet(g_global,"Wrapper/VistaOfferShown","1"); storeSave(g_global,LAUNCHER_INI);
    vistaOffer();
  }
#endif

  if(!firstRun&&!storeHas(g_global,SETUP_DONE_KEY)&&firmware_is_installed()) storeSet(g_global,SETUP_DONE_KEY,"true");
  if(!launch&&strcmp(storeGet(g_global,SETUP_DONE_KEY,"false"),"true")){
    setupScreen();
    if(g_pendingInstall) running=false;
    else if(std::exchange(g_rescanAfterSettings,false)) startGameScan();
  }

  auto selectGame=[&](Game &game){
    recordPlayed(game.key);launchKey=game.key;launch=true;running=false;
  };
  auto changeLibraryTab=[&](int tab){
    selectLibraryTab(tab,sel);keepLibrarySelection=true;
  };
  auto openLibrarySettings=[&](){
    const std::string key=visibleGame(sel)?visibleGame(sel)->key:std::string{};
    g_active=&g_global;runSettingsRoot(nullptr);storeSave(g_global,LAUNCHER_INI);
    if(g_updateInstallExitRequested||g_pendingInstall){running=false;return;}
    if(g_rescanAfterSettings){startGameScan();sel=0;keepLibrarySelection=false;g_rescanAfterSettings=false;}
    else {applySort();sel=visibleIndexForKey(key);}
  };
  auto activateLibraryEmpty=[&](){
    if(g_libraryView==LibraryView::All)openLibrarySettings();else changeLibraryTab(1);
    g_settingsFocused=false;
  };
  auto activateLibraryHeader=[&](int item){
    if(item<libraryTabCount())changeLibraryTab(item);else openLibrarySettings();
    g_settingsFocused=false;
  };
  auto pageLibrary=[&](int direction){
    const int count=(int)g_visibleGames.size();
    if(g_libraryView!=LibraryView::Recent)sel=g_libraryGrid.MovePage(sel,direction);
    else if(count){
      const int page=std::clamp(sel/RECENT_PAGE+direction,0,(count-1)/RECENT_PAGE);
      sel=std::min(page*RECENT_PAGE+sel%RECENT_PAGE,count-1);
    }
    keepLibrarySelection=true;g_settingsFocused=false;
  };
  const PageScope libraryPage([&]{ drawLibrary(sel); });
libraryLoop:
  while(running&&beginUiFrame()){
    if(!g_libraryScan.finalized){
      const std::string selected=keepLibrarySelection&&visibleGame(sel)?visibleGame(sel)->key:std::string{};
      pumpGameScan();sel=selected.empty()?(keepLibrarySelection?0:lastPlayedIndex()):visibleIndexForKey(selected);
    }
    SDL_Event event;navRepeat();
    while(running&&pollUiEvent(event)){
      pumpStick(event);
      layoutLibraryGrid();
      const bool recent=g_libraryView==LibraryView::Recent;
      const int count=(int)g_visibleGames.size();sel=count?std::clamp(sel,0,count-1):0;
      const auto move=[&](int direction){return !count?0:recent?recentMove(sel,direction):g_libraryGrid.Move(sel,direction);};
      if(event.type==SDL_CONTROLLERAXISMOTION&&
         (event.caxis.axis==SDL_CONTROLLER_AXIS_TRIGGERLEFT||event.caxis.axis==SDL_CONTROLLER_AXIS_TRIGGERRIGHT)){
        const size_t trigger=event.caxis.axis==SDL_CONTROLLER_AXIS_TRIGGERLEFT?0:1;
        const bool pressed=event.caxis.value>18000;
        if(pressed&&!g_libraryTriggers[trigger])pageLibrary(trigger?1:-1);
        g_libraryTriggers[trigger]=pressed;continue;
      }
      int tx=0,ty=0;const TouchKind touch=touchFeed(event,&tx,&ty);
      if(touch==TOUCH_SWIPE_L||touch==TOUCH_SWIPE_R){
        const int direction=touch==TOUCH_SWIPE_L?1:-1;
        if(g_touch.y0<88)changeLibraryTab((libraryTabIndex()+direction+libraryTabCount())%libraryTabCount());
        else pageLibrary(direction);
        continue;
      }
      if(touch==TOUCH_SCROLL_UP||touch==TOUCH_SCROLL_DOWN){
        const int direction=touch==TOUCH_SCROLL_UP?1:-1;
        if(count&&recent)sel=std::clamp(sel+direction*g_touchScrollSteps,0,count-1);
        else for(int step=0;step<g_touchScrollSteps;step++)sel=move(direction*2);
        g_settingsFocused=false;keepLibrarySelection=true;continue;
      }
      if(touch==TOUCH_TAP){
        keepLibrarySelection=true;const int header=libraryHeaderHit(tx,ty);
        if(header>=0){activateLibraryHeader(header);continue;}
        if(!count&&ui::Contains(libraryEmptyActionRect(),(float)tx,(float)ty)){activateLibraryEmpty();continue;}
        const int hit=count?gridHitTest(tx,ty,sel):-1;
        if(hit>=0){
          if(hit==sel&&!g_settingsFocused)selectGame(*visibleGame(sel));else sel=hit;
          g_settingsFocused=false;
        }
        continue;
      }
      if(event.type!=SDL_CONTROLLERBUTTONDOWN)continue;
      keepLibrarySelection=true;
      switch(event.cbutton.button){
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT:if(!g_settingsFocused)sel=move(-1);break;
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:if(!g_settingsFocused)sel=move(1);break;
        case SDL_CONTROLLER_BUTTON_DPAD_UP:
          if(!count||(recent?move(-2)==sel:g_libraryGrid.OnTopRow(sel)))g_settingsFocused=true;
          else if(!g_settingsFocused)sel=move(-2);
          break;
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
          if(g_settingsFocused)g_settingsFocused=false;else sel=move(2);
          break;
        case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:changeLibraryTab((libraryTabIndex()+libraryTabCount()-1)%libraryTabCount());break;
        case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:changeLibraryTab((libraryTabIndex()+1)%libraryTabCount());break;
        case SDL_CONTROLLER_BUTTON_START:openLibrarySettings();g_settingsFocused=false;break;
        case BTN_CONFIRM:
          if(g_settingsFocused){openLibrarySettings();g_settingsFocused=false;}
          else if(count)selectGame(*visibleGame(sel));else activateLibraryEmpty();
          break;
        case BTN_Y:
          if(!g_settingsFocused)if(Game *game=visibleGame(sel)){
            const std::string key=game->key;const int result=perGameMenu(*game);
            if(result==1)selectGame(*game);
            else if(result==2){
              releaseGameArtwork(*game);
              g_games.erase(g_games.begin()+(game-g_games.data()));
              applySort();
            }
            else {applySort();sel=visibleIndexForKey(key);}
            beginScreenFx();
          }
          break;
#ifdef __SWITCH2__
        case SDL_CONTROLLER_BUTTON_BACK:
          // Minus: the highlighted game with another Nintendo Switch or Switch 2 console playing it too
          if(!g_settingsFocused)if(Game *game=visibleGame(sel)){
            if(confirmBox("GameShare",{game->title,uiText("Play this game with another Nintendo Switch or Nintendo Switch 2 console?"),
                                       "",uiText("kaiHEN must be running in a game that supports GameShare.")})){
              g_gameShareRequested=true;
              selectGame(*game);
            }
          }
          break;
#endif
        case BTN_CANCEL:
          if(g_settingsFocused)g_settingsFocused=false;
          else if(confirmBox("Exit Vita3K?",{uiText("Return to the HOME Menu?"),uiText("Active background operations will be cancelled safely.")}))running=false;
          break;
      }
    }
    const int count=(int)g_visibleGames.size();
    sel=count?std::clamp(sel,0,count-1):0;
    pollUpdateNotification();renderGrid(sel);waitForNextFrame(!g_libraryScan.finalized);
  }

  g_active=&g_global;
  if(launch) commitAll();
  storeSave(g_global, LAUNCHER_INI);

  const bool installLauncherUpdate=LauncherUpdate_ConsumeInstallationRequest();
  const LauncherUpdateSnapshot updateToInstall=LauncherUpdate_GetSnapshot();
  if(installLauncherUpdate){launch=false;g_pendingInstall=false;}

  bool ready=false;
  if(g_pendingInstall&&toastVisible()){ drawStatus(std::exchange(g_toastMessage,{})); presentUi(); }
  if(launch||g_pendingInstall){
    if(!envHasNextLoad())
      modalMessageStatic("Launch failed",{"This loader cannot start another program: open Vita3K from the Homebrew Menu."});
    else if(!ensureEmu()){
      if(!g_exitRequested) modalMessageStatic("Emulator setup failed",{
        "Could not prepare the bundled Vita3K core.",
        "The SD card may be full or write-protected.",
        "","Free up space and try again."});
    }else if(launch&&!writeConfigYml(buildEffectiveSettings(launchKey)))
      modalMessageStatic("Launch configuration failed",{
        "Vita3K configuration could not be updated safely.",
        "The previous settings were preserved.",
        "Check free SD space and file permissions."});
    else ready=true;
    if(!ready&&!g_directForwarderBoot&&!g_exitRequested){
      launch=g_pendingInstall=false;
#ifdef __SWITCH2__
      g_gameShareRequested=false;
#endif
      running=true;
      goto libraryLoop;
    }
  }

  cleanupLauncher();

  if(installLauncherUpdate){
    if(LauncherUpdate_InstallDownloaded(g_launcherNroPath)){
      if(!updateToInstall.release.tag.empty()) storeSet(g_global,INSTALLED_RELEASE_TAG_KEY,updateToInstall.release.tag.c_str());
    }else storeSet(g_global,UPDATE_ERROR_KEY,LauncherUpdate_GetSnapshot().error.c_str());
    storeSave(g_global,LAUNCHER_INI);
    return 0;
  }
  if(!ready) return 0;

  // With --return, the emulator starts this launcher again at its end.
  std::string args=std::string(EMU_NRO)+(g_pendingInstall?" --install":" -r "+launchKey);
#ifdef __SWITCH2__
  if(!g_pendingInstall&&g_gameShareRequested){
    args+=" --gameshare";
    if(!strcmp(storeGet(g_global,GAMESHARE_PLAYER_KEY,"shared"),"guest")) args+=" --gameshare-guest-only";
  }
#endif
  if(!g_forwarderSelfPath.empty()) args+=" --return \""+g_forwarderSelfPath+"\"";
  envSetNextLoad(EMU_NRO,args.c_str());
  return 0;
}
