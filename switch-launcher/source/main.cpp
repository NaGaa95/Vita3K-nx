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
#include <curl/curl.h>

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdint>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <map>
#include <unordered_map>
#include <deque>
#include <iterator>
#include <array>
#include <climits>
#include <string>
#include <vector>
#include <algorithm>
#include <functional>
#include <initializer_list>
#include <atomic>
#include <mutex>
#include <set>
#include <thread>
#include <condition_variable>
#include <unordered_set>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <dirent.h>
#include <unistd.h>

#include "archivescan.h"
#include "compatdb.h"
#include "griddb.h"
#include "tinyxml2.h"
#include "forwarder.h"
#include "firmware.h"
#include "modules.h"
#include "launcher_update.h"
#include "localization.h"
#include "storage.h"
#include "ui_audio.h"
#include <touch/controller_mapping.h>

// ---------------------------------------------------------------------------
// paths
// ---------------------------------------------------------------------------
// Switch face buttons vs SDL's Xbox naming: Nintendo A=SDL B, B=SDL A, X=SDL Y.
#define BTN_CONFIRM  SDL_CONTROLLER_BUTTON_B  // Nintendo A
#define BTN_CANCEL   SDL_CONTROLLER_BUTTON_A  // Nintendo B
#define BTN_SETTINGS SDL_CONTROLLER_BUTTON_Y  // Nintendo X

// All under sdmc:/switch/vita3k/ (the emulator hardcodes the same dir). On the
// Switch's case-insensitive FS "vita3k" and "Vita3K" are the same folder.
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
#else
static const char *INSTALLED_RELEASE_TAG_KEY = "Wrapper/InstalledReleaseTag";
#endif
static const char *FRONTEND_REQUEST = "sdmc:/switch/vita3k/.frontend_request"; // one-shot request surviving a clean Application restart

// ---------------------------------------------------------------------------
// flat "Section/Key = value" ini store (global launcher.ini + per-game override)
// ---------------------------------------------------------------------------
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

// Consume the request left by Vita3K before appletRestartProgram(). The restart
// intentionally discards the old process/argv, so this is the only state carried
// into the pristine launcher process. Always remove a file we opened: malformed
// or stale requests must never become a permanent startup action.
struct FrontendRequest {
  bool present = false;
};

static FrontendRequest consumeFrontendRequest() {
  FrontendRequest request;
  FILE *f = fopen(FRONTEND_REQUEST, "r");
  if (!f) return request;
  char magic[64] = {0}, action[32] = {0}, title[64] = {0};
  bool ok = fgets(magic,sizeof(magic),f) && fgets(action,sizeof(action),f) && fgets(title,sizeof(title),f);
  fclose(f);
  remove(FRONTEND_REQUEST);
  if (!ok || trim(magic)!="VITA3K_FRONTEND_REQUEST_V1") return request;
  if (trim(action)!="launcher") return request;
  request.present=true;
  return request;
}
static void ensureStoreIndex(const Store &s){
  if(s.indexedSize==s.kv.size())return;
  s.index.clear();s.index.reserve(s.kv.size());
  for(size_t item=0;item<s.kv.size();item++)s.index[s.kv[item].k]=item;
  s.indexedSize=s.kv.size();
}
static void invalidateStoreIndex(Store &s){s.index.clear();s.indexedSize=SIZE_MAX;}
static const char *storeGet(Store &s, const char *key, const char *def) {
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
  // Whole-line reads: the module picker stores a comma-joined list that can run
  // past any fixed buffer, and a split line would corrupt the store.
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

// How many CPU cores this process may actually use. The NPDM of whatever
// launched us decides it: a shortcut built by the installer grants all four,
// while the album-applet path grants three and leaves core 3 unused.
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

static bool storeSave(Store &s, const char *path) {
  mkdir(DATA_DIR, 0777);
  std::string text = "# Vita3K launcher\n";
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

// ---------------------------------------------------------------------------
// settings model (data-driven; one renderer drives every settings screen)
// ---------------------------------------------------------------------------
enum OType { OT_CHOICE, OT_RANGE, OT_SUBMENU, OT_TEXT, OT_STATUS, OT_MULTI };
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
#define O_TEXTG(l,k,d,gk,go)   { l, k, OT_TEXT, nullptr,0, 0,0,0, d, 0, gk, go }
#define O_STATUS(l,k)           { l, k, OT_STATUS, nullptr,0, 0,0,0, nullptr, 0, nullptr, nullptr }
#define O_MULTIG(l,k,d,gk,go)   { l, k, OT_MULTI, nullptr,0, 0,0,0, d, 0, gk, go }

// Vita3K settings. Values are the literal strings written into config.yml
// (see vita3k/config/include/config/config.h). Bools are yaml "true"/"false".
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
#ifdef __SWITCH2__
#define DEFAULT_BACKEND "Vulkan"
#else
#define DEFAULT_BACKEND "Deko3D"
#endif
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
// GPU memory mapping (config key values from renderer.cpp); unmappable ranges silently fall back from External host to Double buffer.
static const Choice C_memmap[]   = { {"External host","external-host"}, {"Double buffer","double-buffer"}, {"Disabled","disabled"} };
static const Choice C_analog[]   = { {"0.5x","0.5"}, {"1.0x","1.0"}, {"1.5x","1.5"}, {"2.0x","2.0"} };
static const Choice C_reartouch[]= { {"Off","off"}, {"ZL + touchscreen","zl"}, {"ZR + touchscreen","zr"}, {"Front and rear together","both"} };
static const Choice C_touchMode[]= { {"Off","off"}, {"Rear preset","rear"}, {"Custom","custom"} };
// Same values, named for the buttons left once L/R and ZL/ZR are swapped.
static const Choice C_reartouchSwap[]= { {"Off","off"}, {"L + touchscreen","zl"}, {"R + touchscreen","zr"}, {"Front and rear together","both"} };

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
  O_CHOICE("LSFG 2x", "switch-lsfg-enabled", C_bool, "false"),
  O_CHOICEG("Flow resolution", "switch-lsfg-flow-scale", C_lsfgFlow,
            LSFG_DEFAULT_FLOW, "switch-lsfg-enabled", "false"),
  O_CHOICEG("Performance mode", "switch-lsfg-performance", C_bool,
            "true", "switch-lsfg-enabled", "false"),
#ifdef __SWITCH2__
  O_CHOICEG("120 Hz Docked Mode", "switch-lsfg-120hz", C_bool,
            "false", "switch-lsfg-enabled", "false"),
#endif
  O_STATUS("Lossless.dll", "lsfg-dll"),
};

// Emulation: module loading plus CPU execution (-> config.yml). The module list
// is only consulted when the mode is not Automatic, so the picker is gated on it.
#ifdef __SWITCH2__
static constexpr char CPU_BOOST_KEY[]="switch-keep-cpu-boost";
// GameShare (Minus on a game): the other console plays with this one, or alone. The core gets it as an
// argument, not through config.yml.
static constexpr char GAMESHARE_PLAYER_KEY[]="switch-gameshare-player";
#endif

static const Opt S_emulation[] = {
#ifdef __SWITCH2__
  O_CHOICE("CPU Boost", CPU_BOOST_KEY, C_bool, "false"),
#endif
  O_CHOICE("Modules mode",      "modules-mode",  C_modules, "0"),
  O_MULTIG("Manual module list", "lle-modules",  "", "modules-mode", "0"),
  O_CHOICE("CPU optimisations", "cpu-opt",       C_bool,    "true"),
  O_CHOICE("Accurate thread scheduling", "accurate-thread-scheduling", C_bool, "false"),
  O_STATUS("Allowed CPU cores", "cpu-cores"),
  O_RANGE("File loading delay (ms)", "file-loading-delay", 0, 30, 1, "0"),
};
// GPU / Graphics (-> config.yml). All three renderers live in one unified NRO.
static const Opt S_graphics[] = {
  O_CHOICE("Renderer",                "backend-renderer",            C_backend, DEFAULT_BACKEND),
  O_CHOICE("GL Thread",               "switch-gl-thread",            C_bool,    "true"),
  O_CHOICE("Resolution scale",        "resolution-multiplier",      C_resmult, "1.0"),
  O_CHOICE("Memory mapping",          "memory-mapping",             C_memmap,  "external-host"),
  O_CHOICE("High accuracy",           "high-accuracy",              C_bool,    "false"),
  O_CHOICE("Full-precision shaders",  "force-full-precision",       C_bool,    "false"),
  O_CHOICE("Screen filter",           "screen-filter",              C_filter,  "Bilinear"),
  O_CHOICE("FSR sharpness",           "fsr-sharpness",              C_fsrSharpness, "0.8"),
  O_CHOICE("Stretch to screen",       "stretch_the_display_area",   C_bool,    "false"),
  O_CHOICE("VSync",                   "v-sync",                     C_bool,    "true"),
  O_CHOICE("Anisotropic filtering",   "anisotropic-filtering",      C_aniso,   "1"),
  O_CHOICE("Disable surface sync",    "disable-surface-sync",       C_bool,    "true"),
  O_CHOICE("Texture cache",           "texture-cache",              C_bool,    "true"),
  O_CHOICE("Async pipeline compile",  "async-pipeline-compilation", C_bool,    "true"),
  O_CHOICE("Show compiling shaders",  "show-compile-shaders",       C_bool,    "true"),
  O_CHOICE("Shader cache",            "shader-cache",               C_bool,    "true"),
  O_CHOICE("Direct SPIR-V",           "spirv-shader",               C_bool,    "false"),
  O_CHOICE("Import textures",         "import-textures",            C_bool,    "false"),
  O_CHOICE("Export textures",         "export-textures",            C_bool,    "false"),
  O_CHOICE("Export as PNG",           "export-as-png",              C_bool,    "true"),
  O_CHOICE("Vblank rate",             "vblank-rate",                C_vblank,  "60"),
  O_CHOICE("Performance overlay",     "performance-overlay",          C_bool,       "false"),
  O_CHOICE("Overlay detail",          "performance-overlay-detail",   C_perfdetail, "0"),
  O_CHOICE("Overlay position",        "performance-overlay-position", C_perfpos,    "0"),
};
// Audio (-> config.yml).
static const Opt S_audio[] = {
  O_RANGE ("Audio volume",      "audio-volume",  0, 100, 5, "100"),
  O_CHOICE("NGS audio support", "ngs-enable",    C_bool,    "true"),
};
// System (-> config.yml).
static const Opt S_system[] = {
  O_CHOICE("System language",   "sys-lang",        C_syslang, "1"),
  O_CHOICE("Enter button",      "sys-button",      C_sysbtn,  "1"),
  O_CHOICE("Date format",       "sys-date-format", C_datefmt, "2"),
  O_CHOICE("Time format",       "sys-time-format", C_timefmt, "0"),
  O_CHOICE("PS TV mode",        "pstv-mode",       C_bool,    "false"),
};
// Network (-> config.yml).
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
// Controller (-> config.yml). The direct libnx input path consumes these Switch
// settings; SDL controller bind arrays remain unused on Horizon.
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
};

// Launcher-only preferences. These keys never enter Vita3K's config.yml.
static const Opt S_launcher[] = {
  O_CHOICE("Language",          "Wrapper/Language",       C_launcherLanguage, "system"),
  O_CHOICE("Theme",             "Wrapper/Theme",          C_launcherTheme, "xmb"),
  O_CHOICE("Launcher rotation", "Wrapper/LauncherRotation", C_launcherRotation, "0"),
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
struct Screen { const char *title; const Opt *opts; int n; bool binds; };
static const Screen g_screens[SCR_COUNT] = {
  { "Frame Generation",  S_framegen,   (int)(sizeof(S_framegen)/sizeof(Opt)),   false },
  { "Emulation",         S_emulation,  (int)(sizeof(S_emulation)/sizeof(Opt)),  false },
  { "GPU / Graphics",    S_graphics,   (int)(sizeof(S_graphics)/sizeof(Opt)),   false },
  { "Audio",             S_audio,      (int)(sizeof(S_audio)/sizeof(Opt)),      false },
  { "System",            S_system,     (int)(sizeof(S_system)/sizeof(Opt)),     false },
  { "Network",           S_network,    (int)(sizeof(S_network)/sizeof(Opt)),    false },
  { "Controller",        S_controller, (int)(sizeof(S_controller)/sizeof(Opt)), false },
  { "Touch controls",    S_touch,      (int)(sizeof(S_touch)/sizeof(Opt)),      false },
};

// commit every managed option of the active store (so what was shown persists)
static void commitAll() {
  for (int s = 0; s < SCR_COUNT; s++)
    for (int i = 0; i < g_screens[s].n; i++) {
      const Opt &o = g_screens[s].opts[i];
      if (o.key && (o.type == OT_CHOICE || o.type == OT_RANGE || o.type == OT_TEXT || o.type == OT_MULTI)) {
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
  if (!gameKey.empty())
    storeLoad(perGame, (std::string(GAMECFG_DIR) + "/" + gameKey + ".ini").c_str());
  std::vector<KV> out;
  for (int s = 0; s < SCR_COUNT; s++)
    for (int i = 0; i < g_screens[s].n; i++) {
      const Opt &o = g_screens[s].opts[i];
      if (!o.key) continue;
#ifdef __SWITCH2__
      if (strcmp(o.key,CPU_BOOST_KEY)==0 || strcmp(o.key,GAMESHARE_PLAYER_KEY)==0) continue;
#endif
      const char *v = nullptr;
      for (auto &e : perGame.kv)  if (e.k == o.key) { v = e.v.c_str(); break; }
      if (!v) for (auto &e : g_global.kv) if (e.k == o.key) { v = e.v.c_str(); break; }
      out.push_back({ o.key, v ? v : (o.def ? o.def : "") });
    }
  const auto backend = std::find_if(out.begin(), out.end(), [](const KV &e){ return e.k == "backend-renderer"; });
  if (backend != out.end() && backend->v != "Vulkan" && backend->v != "Deko3D") {
    const auto lsfg = std::find_if(out.begin(), out.end(), [](const KV &e){ return e.k == "switch-lsfg-enabled"; });
    if (lsfg != out.end()) lsfg->v = "false";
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

// Write sdmc:/switch/vita3k/config.yml (flat "key: value" YAML) from the effective
// settings. Vita3K fills any unspecified option from its own defaults on load.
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
  // lle-modules has to be a real YAML sequence: yaml-cpp throws on a scalar and
  // Vita3K then discards the entire config file rather than just this key.
  text += "lle-modules: [";
  bool firstModule = true;
  for (const std::string &name : splitCsv(modules)) {
    if (!firstModule) text += ", ";
    text += "\"" + name + "\"";
    firstModule = false;
  }
  text += "]\n";
  // Vector-typed keys the launcher doesn't edit -> empty YAML lists, so the
  // emulator keeps its default controller mapping.
  text += "controller-binds: []\ncontroller-axis-binds: []\n";
  // The emulator picks a user of its own when none is selected, but the launcher
  // rewrites config.yml on every launch, so an explicit choice has to be restated.
  // Emitted only when set: a bare "user-id:" parses as YAML null, and as<std::string>
  // then throws, which makes Vita3K discard the whole config file rather than one key.
  const std::string selectedUser = storeGet(g_global, "Wrapper/UserId", "");
  if (!selectedUser.empty())
    text += "user-id: " + selectedUser + "\n";
  // Release builds keep the SD card clean: no log file at all.
  text += "log-level: 5\nfile-logging: false\n";
  return writeAtomicText(CONFIG_YML, text);
}

// ---------------------------------------------------------------------------
// SDL / assets
// ---------------------------------------------------------------------------
static SDL_Window   *g_win = nullptr;
static SDL_Renderer *g_ren = nullptr;
static TTF_Font     *g_font = nullptr, *g_font_sm = nullptr, *g_font_big = nullptr, *g_font_caption = nullptr;
static TTF_Font *g_font_hint=nullptr;
static PlSharedFontType g_requestedFontType=PlSharedFontType_Standard;
static SDL_Texture  *g_logo = nullptr;
static int SW = 1280, SH = 720;
static int g_outputW = 1280, g_outputH = 720;
static float g_uiScale = 1.0f;
static float g_fontScale = 1.0f;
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
static bool g_griddbReady = false;
static std::atomic_bool g_usbReady{false};
static std::string g_usbError;
static std::atomic_bool g_storageWorkerComplete{true};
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
static SDL_Texture *g_roundTexture = nullptr;
static int g_footN=0;

static SDL_Color COL_BG    = { 8, 12, 24, 255 };
static SDL_Color COL_TXT   = { 235, 239, 247, 255 };
static SDL_Color COL_DIM   = { 151, 163, 184, 255 };
static SDL_Color COL_HI    = { 100, 211, 255, 255 };
static SDL_Color COL_VAL   = { 255, 215, 120, 255 };
static SDL_Color COL_SEL   = { 116, 200, 255, 255 };
static SDL_Color COL_PANEL = { 16, 23, 39, 184 };
static SDL_Color COL_CARD  = { 22, 30, 49, 214 };
static SDL_Color COL_FOCUS = { 28, 69, 92, 210 };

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
static void border(int x,int y,int w,int h,int t, SDL_Color c){ SDL_SetRenderDrawColor(g_ren,c.r,c.g,c.b,c.a); for(int i=0;i<t;i++){ SDL_Rect r={x-i,y-i,w+2*i,h+2*i}; SDL_RenderDrawRect(g_ren,&r); } }

struct TextKey {
  TTF_Font *font;
  Uint32 color;
  std::string text;
  bool operator==(const TextKey &other) const {
    return font == other.font && color == other.color && text == other.text;
  }
};

struct TextKeyHash {
  size_t operator()(const TextKey &key) const {
    size_t hash = std::hash<std::string>{}(key.text);
    hash ^= std::hash<TTF_Font *>{}(key.font) + 0x9e3779b9 + (hash << 6) + (hash >> 2);
    hash ^= std::hash<Uint32>{}(key.color) + 0x9e3779b9 + (hash << 6) + (hash >> 2);
    return hash;
  }
};

struct TextEntry {
  SDL_Texture *texture;
  float width;
  float height;
  size_t bytes;
  Uint64 use;
};

struct MetricKey {
  TTF_Font *font;
  std::string text;
  bool operator==(const MetricKey &other) const { return font == other.font && text == other.text; }
};

struct MetricKeyHash {
  size_t operator()(const MetricKey &key) const {
    size_t hash = std::hash<std::string>{}(key.text);
    return hash ^ (std::hash<TTF_Font *>{}(key.font) + 0x9e3779b9 + (hash << 6) + (hash >> 2));
  }
};

struct MetricEntry { int width; Uint64 use; };

struct EllipsisKey {
  TTF_Font *font;
  int maxWidth;
  std::string text;
  bool operator==(const EllipsisKey &other) const {
    return font == other.font && maxWidth == other.maxWidth && text == other.text;
  }
};

struct EllipsisKeyHash {
  size_t operator()(const EllipsisKey &key) const {
    size_t hash = std::hash<std::string>{}(key.text);
    hash ^= std::hash<TTF_Font *>{}(key.font) + 0x9e3779b9 + (hash << 6) + (hash >> 2);
    hash ^= std::hash<int>{}(key.maxWidth) + 0x9e3779b9 + (hash << 6) + (hash >> 2);
    return hash;
  }
};

struct EllipsisEntry { std::string text; Uint64 use; };

static std::unordered_map<TextKey, TextEntry, TextKeyHash> g_textCache;
static std::unordered_map<MetricKey, MetricEntry, MetricKeyHash> g_metricCache;
static std::unordered_map<EllipsisKey, EllipsisEntry, EllipsisKeyHash> g_ellipsisCache;
static size_t g_textCacheBytes = 0;
static Uint64 g_textUseSerial = 0;
static constexpr size_t TEXT_CACHE_LIMIT = 512;
static constexpr size_t TEXT_CACHE_BYTES = 12 * 1024 * 1024;   // for text up to 1080p: see textCacheBytes
static constexpr size_t METRIC_CACHE_LIMIT = 2048;
static constexpr size_t ELLIPSIS_CACHE_LIMIT = 512;

static Uint32 packColor(SDL_Color color) {
  return (Uint32)color.r | ((Uint32)color.g << 8) | ((Uint32)color.b << 16) | ((Uint32)color.a << 24);
}

static void rememberTextMetric(TTF_Font *font, const std::string &text, int width) {
  MetricKey key{font, text};
  auto found = g_metricCache.find(key);
  if (found != g_metricCache.end()) {
    found->second.width = width;
    found->second.use = ++g_textUseSerial;
    return;
  }
  if (g_metricCache.size() >= METRIC_CACHE_LIMIT) {
    auto victim = g_metricCache.begin();
    for (auto it = std::next(g_metricCache.begin()); it != g_metricCache.end(); ++it)
      if (it->second.use < victim->second.use) victim = it;
    g_metricCache.erase(victim);
  }
  g_metricCache.emplace(std::move(key), MetricEntry{width, ++g_textUseSerial});
}

// Text textures are at output resolution: scale the 1080p budget by area.
static size_t textCacheBytes() {
  const float scale = std::max(1.5f, g_fontScale) / 1.5f;
  return (size_t)((float)TEXT_CACHE_BYTES * scale * scale);
}
static void evictTextEntries(size_t incomingBytes) {
  const size_t budget = textCacheBytes();
  while (!g_textCache.empty() &&
         (g_textCache.size() >= TEXT_CACHE_LIMIT || g_textCacheBytes > budget - incomingBytes)) {
    auto victim = g_textCache.begin();
    for (auto it = std::next(g_textCache.begin()); it != g_textCache.end(); ++it)
      if (it->second.use < victim->second.use) victim = it;
    SDL_DestroyTexture(victim->second.texture);
    g_textCacheBytes -= victim->second.bytes;
    g_textCache.erase(victim);
  }
}

static void clearTextCaches() {
  for (auto &entry : g_textCache) SDL_DestroyTexture(entry.second.texture);
  g_textCache.clear();
  g_metricCache.clear();
  g_ellipsisCache.clear();
  g_textCacheBytes = 0;
  g_textUseSerial = 0;
}

static void applyLauncherAppearance() {
  LauncherTheme previous = g_launcherTheme;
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

  COL_BG={0,8,16,255};COL_TXT={235,248,255,255};COL_DIM={143,192,216,255};
  COL_HI={118,222,255,255};COL_VAL={194,239,255,255};COL_SEL={61,183,235,255};
  COL_PANEL={4,31,50,255};COL_CARD={5,35,56,218};COL_FOCUS={12,76,108,255};
  if (previous != g_launcherTheme && g_ren)
    clearTextCaches();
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



struct TextScroll { std::string text; Uint32 since=0; };
static std::map<std::pair<int,int>,TextScroll> g_textScroll;
static bool g_scrollTextActive=false;
static int textScrollOffset(int x,int y,int span,const char *text){
  g_scrollTextActive=true;
  if(g_textScroll.size()>64)g_textScroll.clear();
  auto &scroll=g_textScroll[{x,y}];
  const Uint32 now=SDL_GetTicks();
  if(scroll.text!=text){scroll.text=text;scroll.since=now;}
  const float travel=span/45.0f,pause=0.9f;
  const float phase=std::fmod((now-scroll.since)/1000.0f,2*(travel+pause));
  if(phase<pause)return 0;
  if(phase<pause+travel)return (int)((phase-pause)*45);
  if(phase<2*pause+travel)return span;
  return std::max(0,span-(int)((phase-2*pause-travel)*45));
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
  g_scrollTextActive=false;g_footN=0;
  SDL_RenderSetClipRect(g_ren,nullptr);
  SDL_SetRenderDrawColor(g_ren,COL_BG.r,COL_BG.g,COL_BG.b,255);SDL_RenderClear(g_ren);
  if(g_launcherTheme==LauncherTheme::Classic){drawClassicBackground();return;}
  ensureGlowTexture();
  drawXmbBackground(g_uiAnimations?SDL_GetTicks()/1000.f:0.f);
  if(g_glowTexture){SDL_SetTextureColorMod(g_glowTexture,255,255,255);SDL_SetTextureAlphaMod(g_glowTexture,255);}
}

static void roundedRect(int x,int y,int width,int height,int radius,SDL_Color color){
  if(width<=0||height<=0)return;
  const int r=std::min({radius,width/2,height/2});
  if(!g_roundTexture&&g_ren){
    SDL_Surface *surface=SDL_CreateRGBSurfaceWithFormat(0,32,32,32,SDL_PIXELFORMAT_RGBA32);
    if(surface){
      for(int py=0;py<32;py++){
        auto *row=(Uint32*)((Uint8*)surface->pixels+py*surface->pitch);
        for(int px=0;px<32;px++){
          const float dx=px-15.5f,dy=py-15.5f;
          const Uint8 alpha=(Uint8)(255*std::clamp(16.f-std::sqrt(dx*dx+dy*dy),0.f,1.f));
          row[px]=SDL_MapRGBA(surface->format,255,255,255,alpha);
        }
      }
      g_roundTexture=SDL_CreateTextureFromSurface(g_ren,surface);SDL_FreeSurface(surface);
      if(g_roundTexture)SDL_SetTextureBlendMode(g_roundTexture,SDL_BLENDMODE_BLEND);
    }
  }
  if(!g_roundTexture||r<1){fillRect(x,y,width,height,color);return;}
  fillRect(x+r,y,width-r*2,height,color);
  fillRect(x,y+r,r,height-r*2,color);fillRect(x+width-r,y+r,r,height-r*2,color);
  SDL_SetTextureColorMod(g_roundTexture,color.r,color.g,color.b);SDL_SetTextureAlphaMod(g_roundTexture,color.a);
  for(int corner=0;corner<4;corner++){
    const SDL_Rect source={(corner&1)*16,(corner>>1)*16,16,16};
    const SDL_FRect destination=pixelAlignedRect(x+((corner&1)?width-r:0),y+((corner>>1)?height-r:0),r,r);
    SDL_RenderCopyF(g_ren,g_roundTexture,&source,&destination);
  }
}
static void roundedPanel(int x,int y,int width,int height,SDL_Color face,SDL_Color edge,int radius=8,int thickness=1){
  roundedRect(x,y,width,height,radius,edge);
  roundedRect(x+thickness,y+thickness,width-2*thickness,height-2*thickness,std::max(0,radius-thickness),face);
}
static void glassPanel(int x,int y,int width,int height) {
  roundedPanel(x,y,width,height,COL_PANEL,(SDL_Color){255,255,255,24});
}
static void drawButtonPanel(int x,int y,int width,int height,bool selected){
  roundedPanel(x,y,width,height,selected?COL_FOCUS:COL_CARD,selected?COL_SEL:SDL_Color{255,255,255,28},6);
}
static void drawProgressBar(int x,int y,int width,int height,double fraction){
  roundedRect(x,y,width,height,height/2,COL_CARD);
  const int filled=(int)(width*std::clamp(fraction,0.0,1.0));
  if(filled>0)roundedRect(x,y,filled,height,height/2,COL_SEL);
}

static void drawRowHighlight(int x,int y,int width,int height){
  roundedRect(x,y,width,height,4,COL_FOCUS);
  fillRect(x,y+height/5,3,height*3/5,COL_SEL);
}

// Layout uses 720p coordinates; text textures retain the output resolution.
static int fontMetric(int pixels){ return (int)std::ceil(pixels/(g_fontScale>0.f?g_fontScale:1.f)); }
static int fontHeight(TTF_Font *font){ return font?fontMetric(TTF_FontHeight(font)):0; }

static void drawText(TTF_Font*f,int x,int y,const char*s,SDL_Color c){
  if(!f||!s||!*s) return;
  TextKey key{f,packColor(c),s};
  auto found=g_textCache.find(key);
  if(found!=g_textCache.end()){
    found->second.use=++g_textUseSerial;
    SDL_FRect d={(float)x,(float)y,found->second.width,found->second.height};
    SDL_RenderCopyF(g_ren,found->second.texture,nullptr,&d);
    return;
  }
  SDL_Surface*sf=TTF_RenderUTF8_Blended(f,s,c); if(!sf) return;
  SDL_Texture*t=SDL_CreateTextureFromSurface(g_ren,sf);
  const size_t bytes=(size_t)sf->w*(size_t)sf->h*4;
  const float w=sf->w/(g_fontScale>0.f?g_fontScale:1.f),h=sf->h/(g_fontScale>0.f?g_fontScale:1.f);
  SDL_FreeSurface(sf);
  if(!t) return;
  rememberTextMetric(f,s,(int)std::ceil(w));
  if(bytes<=textCacheBytes()){
    evictTextEntries(bytes);
    TextEntry entry{t,w,h,bytes,++g_textUseSerial};
    auto inserted=g_textCache.emplace(std::move(key),entry);
    g_textCacheBytes+=bytes;
    SDL_FRect d={(float)x,(float)y,w,h}; SDL_RenderCopyF(g_ren,inserted.first->second.texture,nullptr,&d);
  } else {
    SDL_FRect d={(float)x,(float)y,w,h}; SDL_RenderCopyF(g_ren,t,nullptr,&d); SDL_DestroyTexture(t);
  }
}
static int textW(TTF_Font*f,const char*s){
  if(!f||!s||!*s) return 0;
  MetricKey key{f,s}; auto found=g_metricCache.find(key);
  if(found!=g_metricCache.end()){ found->second.use=++g_textUseSerial; return found->second.width; }
  int w=0,h=0; if(TTF_SizeUTF8(f,s,&w,&h)!=0) return 0;
  w=fontMetric(w); rememberTextMetric(f,s,w); return w;
}

static const std::string &ellipsizedText(TTF_Font *font, const std::string &text, int maxWidth) {
  EllipsisKey key{font,maxWidth,text};
  auto found=g_ellipsisCache.find(key);
  if(found!=g_ellipsisCache.end()){ found->second.use=++g_textUseSerial; return found->second.text; }

  std::vector<size_t> boundaries{0};
  for(size_t i=0;i<text.size();){
    const unsigned char lead=(unsigned char)text[i];
    size_t length=lead<0x80?1:(lead&0xe0)==0xc0?2:(lead&0xf0)==0xe0?3:(lead&0xf8)==0xf0?4:1;
    if(i+length>text.size()) length=1;
    for(size_t j=1;j<length;j++) if(((unsigned char)text[i+j]&0xc0)!=0x80){ length=1; break; }
    i+=length; boundaries.push_back(i);
  }
  size_t low=0,high=boundaries.size()-1;
  while(low<high){
    size_t middle=(low+high+1)/2;
    std::string candidate=text.substr(0,boundaries[middle])+"...";
    if(textW(font,candidate.c_str())<=maxWidth) low=middle; else high=middle-1;
  }
  std::string shortened=text.substr(0,boundaries[low])+"...";
  if(g_ellipsisCache.size()>=ELLIPSIS_CACHE_LIMIT){
    auto victim=g_ellipsisCache.begin();
    for(auto it=std::next(g_ellipsisCache.begin());it!=g_ellipsisCache.end();++it)
      if(it->second.use<victim->second.use) victim=it;
    g_ellipsisCache.erase(victim);
  }
  auto inserted=g_ellipsisCache.emplace(std::move(key),EllipsisEntry{std::move(shortened),++g_textUseSerial});
  return inserted.first->second.text;
}
static std::string fittedText(TTF_Font *font,const std::string &text,int maxWidth){
  if(maxWidth<=0) return {};
  if(textW(font,text.c_str())<=maxWidth) return text;
  return ellipsizedText(font,text,maxWidth);
}
static void drawTextR(TTF_Font*f,int xr,int y,const char*s,SDL_Color c){ drawText(f,xr-textW(f,s),y,s,c); }
static void drawTextC(TTF_Font*f,int cx,int y,const char*s,SDL_Color c){ drawText(f,cx-textW(f,s)/2,y,s,c); }

static void drawTitleCell(int cx,int cellW,int y,const std::string&title,bool sel,SDL_Color col);
static void downloadAllCovers();
static void downloadCompatibilityDatabase();
static void rmrf(const std::string &path);
static bool ensureDirectory(const char *path);
static const char *tr(const char *text){return LauncherLocalization::Translate(text?text:"").data();}
static std::string uiText(const char *text);
static void toast(const char *msg);
static void toastStatic(const char *msg);
static void modalMessage(const char *title, const std::vector<std::string> &lines);
static void modalMessageStatic(const char *title,std::initializer_list<const char*> lines);
static bool confirmBox(const char *title, const std::vector<std::string> &lines);
static bool confirmBoxStatic(const char *title,std::initializer_list<const char*> lines);
static std::string uiText(const char *text);
// The caller owns the page and row for the duration of the dropdown.
struct DropdownAnchor {
  SDL_Rect row{};
  std::function<void()> drawPage;
};

enum class RowSwitch { None, Off, On, DisabledOff, DisabledOn };
static RowSwitch rowSwitch(bool on,bool enabled=true) {
  if(!enabled) return on?RowSwitch::DisabledOn:RowSwitch::DisabledOff;
  return on?RowSwitch::On:RowSwitch::Off;
}

static int dropdown(const DropdownAnchor &anchor,const char *const *labels,int count,int current,
                    bool localizeChoices=false);
static bool promptText(const char *header, const char *initial, char *out, size_t outSize);
static bool promptTextAdvanced(const char *header,const char *initial,char *out,size_t outSize,
                               bool password,bool allowEmpty);
static void beginScreenFx();
static void drawFadeIn();
static int topBarH();
static void drawHeader(const char *title,const char *ctx);
static void drawLocalizedHeader(const char *title,const char *ctx);
static void drawScrollTextR(TTF_Font *font,int xRight,int y,int maxWidth,const char *text,SDL_Color color);
static void drawScrollTextL(TTF_Font *font,int x,int y,int maxWidth,const char *text,SDL_Color color);
static void listCol(int *colX,int *colW,int *labelX,int *valX);
static void firmwareSetupFlow();
static void drawSetupProgress(int pct,const char *msg,const char *detail=nullptr,bool cancellable=false);
static void runUpdateScreen();
static std::string installedReleaseTag();
static std::string launcherUpdateStatusText();
static void pollUpdateNotification();
static void drawUpdateNotification();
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

// --- Nintendo-style button glyphs (drawn once): face buttons are circles, shoulders pills.
static SDL_Texture *g_gA=nullptr,*g_gB=nullptr,*g_gX=nullptr,*g_gY=nullptr,
                   *g_gPlus=nullptr,*g_gMinus=nullptr,*g_gLeftRight=nullptr;
// Supersample: render at GLYPH_SSx the display size and downscale for smooth edges.
static const int GLYPH_SS = 3;
static SDL_Texture *makeGlyph(const char *label, bool pill){
  if(!g_font_sm || !g_font_big) return nullptr;
  const int S=GLYPH_SS, base=26;
  int H=base*S, W=(pill? base*8/5 : base)*S;
  SDL_Texture *t=SDL_CreateTexture(g_ren,SDL_PIXELFORMAT_RGBA8888,SDL_TEXTUREACCESS_TARGET,W,H);
  if(!t) return nullptr;
  SDL_SetTextureBlendMode(t,SDL_BLENDMODE_BLEND);
  SDL_Texture *previous=SDL_GetRenderTarget(g_ren);
  float scaleX=1.0f,scaleY=1.0f; SDL_RenderGetScale(g_ren,&scaleX,&scaleY);
  SDL_SetRenderTarget(g_ren,t);
  SDL_RenderSetScale(g_ren,1.0f,1.0f);
  SDL_SetRenderDrawColor(g_ren,0,0,0,0); SDL_RenderClear(g_ren);
  const SDL_Color face={242,244,246,255},ink={18,20,24,255};
  roundedRect(0,0,W,H,H/2,face);
  SDL_Surface *sf=TTF_RenderUTF8_Blended(g_font_big,label,ink);
  if(sf){ SDL_Texture *lt=SDL_CreateTextureFromSurface(g_ren,sf);
    if(lt) SDL_SetTextureBlendMode(lt,SDL_BLENDMODE_BLEND);
    int inner=H*56/100, lw=sf->w, lh=sf->h;
    if(lh>0){ lw=lw*inner/lh; lh=inner; }
    SDL_Rect d={(W-lw)/2,(H-lh)/2,lw,lh}; SDL_FreeSurface(sf);
    if(lt){ SDL_RenderCopy(g_ren,lt,nullptr,&d); SDL_DestroyTexture(lt); } }
  SDL_SetRenderTarget(g_ren,previous);
  SDL_RenderSetScale(g_ren,scaleX,scaleY);
  return t;
}
static void makeGlyphs(){
  g_gA=makeGlyph("A",false); g_gB=makeGlyph("B",false);
  g_gX=makeGlyph("X",false); g_gY=makeGlyph("Y",false);
  g_gPlus=makeGlyph("+",false); g_gMinus=makeGlyph("-",false);
  g_gLeftRight=makeGlyph("< >",true);
}

static PlSharedFontType requestedUiFontType(){
  const std::string_view language=LauncherLocalization::CurrentLanguage();
  if(language=="zh-Hans") return PlSharedFontType_ChineseSimplified;
  if(language=="zh-Hant") return PlSharedFontType_ChineseTraditional;
  return PlSharedFontType_Standard;
}

static void destroyGlyphs(){
  SDL_Texture **glyphs[] = { &g_gA, &g_gB, &g_gX, &g_gY, &g_gPlus, &g_gMinus, &g_gLeftRight };
  for(SDL_Texture **glyph:glyphs){
    if(*glyph) SDL_DestroyTexture(*glyph);
    *glyph=nullptr;
  }
}

static bool openLauncherFontSet(PlSharedFontType type,TTF_Font *&small,TTF_Font *&normal,
                                TTF_Font *&large,TTF_Font *&caption,TTF_Font *&hint){
  PlFontData data{};
  if(R_FAILED(plGetSharedFontByType(&data,type))||!data.address||!data.size||data.size>INT_MAX) return false;
  auto openFont=[&](int size)->TTF_Font*{
    SDL_RWops *rw=SDL_RWFromConstMem(data.address,(int)data.size);
    return rw?TTF_OpenFontRW(rw,1,(int)std::lround(size*g_uiScale)):nullptr;
  };
  small=openFont(20);
  normal=openFont(26);
  large=openFont(32);
  caption=openFont(14);
  hint=openFont(18);
  if(small&&normal&&large&&caption&&hint) return true;
  if(small) TTF_CloseFont(small);
  if(normal) TTF_CloseFont(normal);
  if(large) TTF_CloseFont(large);
  if(caption) TTF_CloseFont(caption);
  if(hint) TTF_CloseFont(hint);
  small=normal=large=caption=hint=nullptr;
  return false;
}
static bool loadUiFonts(){
  const PlSharedFontType requested=requestedUiFontType();
  if(g_requestedFontType==requested&&g_font_sm&&g_font&&g_font_big&&g_font_caption&&g_font_hint&&
     g_fontScale==g_uiScale) return true;
  TTF_Font *small=nullptr,*normal=nullptr,*large=nullptr,*caption=nullptr,*hint=nullptr;
  if(!openLauncherFontSet(requested,small,normal,large,caption,hint)) return false;
  clearTextCaches();
  destroyGlyphs();
  if(g_font_sm) TTF_CloseFont(g_font_sm);
  if(g_font) TTF_CloseFont(g_font);
  if(g_font_big) TTF_CloseFont(g_font_big);
  if(g_font_caption) TTF_CloseFont(g_font_caption);
  if(g_font_hint) TTF_CloseFont(g_font_hint);
  g_fontScale=g_uiScale;
  g_font_sm=small; g_font=normal; g_font_big=large; g_font_caption=caption; g_font_hint=hint;
  g_requestedFontType=requested;
  makeGlyphs();
  return true;
}

struct FootItem { const char *button; const char *label; };
static SDL_Rect g_footHit[10];
static int g_footButton[10];

static SDL_Texture *buttonGlyph(const char *button){
  if(!button) return nullptr;
  if(!strcmp(button,"A")) return g_gA;
  if(!strcmp(button,"B")) return g_gB;
  if(!strcmp(button,"X")) return g_gX;
  if(!strcmp(button,"Y")) return g_gY;
  if(!strcmp(button,"+")) return g_gPlus;
  if(!strcmp(button,"-")) return g_gMinus;
  if(!strcmp(button,"Left / Right")) return g_gLeftRight;
  return nullptr;
}

static void buttonHintSize(const char *button,int &width,int &height){
  SDL_Texture *glyph=buttonGlyph(button);
  width=height=0;
  if(glyph){
    SDL_QueryTexture(glyph,nullptr,nullptr,&width,&height);
    width/=GLYPH_SS; height/=GLYPH_SS;
  } else if(button&&button[0]) {
    width=textW(g_font_hint,button)+14;
    height=fontHeight(g_font_hint)+6;
  }
}

static void drawButtonGlyph(int x,int cy,const char *button){
  SDL_Texture *glyph=buttonGlyph(button);
  int width=0,height=0; buttonHintSize(button,width,height);
  if(glyph){
    SDL_Rect destination={x,cy-height/2,width,height};
    SDL_RenderCopy(g_ren,glyph,nullptr,&destination);
  } else if(button&&button[0]) {
    roundedPanel(x,cy-height/2,width,height,COL_CARD,COL_DIM,height/2);
    drawTextC(g_font_hint,x+width/2,cy-fontHeight(g_font_hint)/2,button,COL_TXT);
  }
}

struct FooterLayout {
  int itemWidth[10]{},gapAfter[10]{},rowStart[10]{},rowEnd[10]{},rowWidth[10]{};
  int rowCount=0,rowSpacing=0,height=0;
};
static FooterLayout measureFooter(const FootItem *it,int n){
  FooterLayout result;
  const int gap=8,pairGap=26,glyphGap=16;
  const int fh=fontHeight(g_font_hint),maxWidth=std::max(80,SW-160);
  for(int i=0;i<n&&i<10;i++){
    int gw=0,gh=0; buttonHintSize(it[i].button,gw,gh);
    const bool label=it[i].label&&it[i].label[0];
    result.itemWidth[i]=gw+(label?gap+textW(g_font_hint,tr(it[i].label)):0);
    result.gapAfter[i]=label?pairGap:glyphGap;
  }
  for(int first=0;first<n&&first<10;){
    int last=first,width=0;
    while(last<n&&last<10){
      const int added=result.itemWidth[last]+(last>first?result.gapAfter[last-1]:0);
      if(last>first&&width+added>maxWidth) break;
      width+=added; last++;
    }
    result.rowStart[result.rowCount]=first;
    result.rowEnd[result.rowCount]=last;
    result.rowWidth[result.rowCount]=width;
    result.rowCount++; first=last;
  }
  result.rowSpacing=fh+22;
  result.height=(std::max(1,result.rowCount)-1)*result.rowSpacing+fh+32;
  return result;
}

static void drawLauncherMark(int cy){
  if(!g_logo) return;
  int w=0,h=0; SDL_QueryTexture(g_logo,nullptr,nullptr,&w,&h);
  if(h<1) return;
  const SDL_Rect rect{40,cy-48,w*64/h,64};
  SDL_RenderCopy(g_ren,g_logo,nullptr,&rect);
}

static void drawFooterHints(const FootItem *it,int n,int cy){
  const FooterLayout layout=measureFooter(it,n);
  const int rowCount=layout.rowCount,rowSpacing=layout.rowSpacing;
  const int fh=fontHeight(g_font_hint),gap=8;
  const bool screenBottom=cy>=SH-64;
  if(screenBottom) drawLauncherMark(cy);
  g_footN=0;
  for(int row=0;row<rowCount;row++){
    const int rowY=cy-(rowCount-1-row)*rowSpacing;
    int x=screenBottom?SW-40-layout.rowWidth[row]:(SW-layout.rowWidth[row])/2;
    for(int i=layout.rowStart[row];i<layout.rowEnd[row];i++){
      int gw=0,gh=0; buttonHintSize(it[i].button,gw,gh);
      const int x0=x;
      drawButtonGlyph(x,rowY,it[i].button);
      x+=gw;
      const bool label=it[i].label&&it[i].label[0];
      if(label){
        const char *localized=tr(it[i].label);
        x+=gap;
        drawText(g_font_hint,x,rowY-fh/2,localized,COL_TXT);
        x+=textW(g_font_hint,localized);
      }
      if(g_footN<10){
        g_footHit[g_footN]={x0-4,rowY-std::max(gh,fh)/2-8,(x-x0)+8,std::max(gh,fh)+16};
        const char *button=it[i].button;
        g_footButton[g_footN]=
          !button?-1:
          !strcmp(button,"A")?BTN_CONFIRM:
          !strcmp(button,"B")?BTN_CANCEL:
          !strcmp(button,"X")?BTN_SETTINGS:
          !strcmp(button,"Y")?SDL_CONTROLLER_BUTTON_X:
          !strcmp(button,"+")?SDL_CONTROLLER_BUTTON_START:
          !strcmp(button,"-")?SDL_CONTROLLER_BUTTON_BACK:-1;
        g_footN++;
      }
      if(i+1<layout.rowEnd[row]) x+=layout.gapAfter[i];
    }
  }
}

#ifdef __SWITCH2__
static std::array<FootItem,4> libraryFooter(){
  return {{{"A","Launch"},{"Y","Game menu"},{"-","GameShare"},{"B","Quit"}}};
}
// Minus on a game: it starts with a GameShare session
static bool g_gameShareRequested=false;
#else
static std::array<FootItem,3> libraryFooter(){
  return {{{"A","Launch"},{"Y","Game menu"},{"B","Quit"}}};
}
#endif


static bool pressFooterButton(int x,int y){
  for(int i=0;i<g_footN;i++){
    const SDL_Rect &rect=g_footHit[i];
    if(g_footButton[i]<0||x<rect.x||x>=rect.x+rect.w||y<rect.y||y>=rect.y+rect.h) continue;
    SDL_Event press{}; press.type=SDL_CONTROLLERBUTTONDOWN;
    press.cbutton.button=(Uint8)g_footButton[i];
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
static constexpr Uint32 USB_STATUS_EVENT=SDL_USEREVENT+2;
static void pumpCoverDecodeResults();
static void cancelQueuedCoverDecodes();
static void stopCoverDecodeWorker();

static void storageStatusWake(void*){
  if(!g_sdlReady)return;
  SDL_Event event{};event.type=USB_STATUS_EVENT;SDL_PushEvent(&event);
}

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

static bool beginUiFrame() {
  if (g_exitRequested) return false;
  if (!appletMainLoop()) {
    g_exitRequested = true;
    return false;
  }
  if(g_pad&&!SDL_GameControllerGetAttached(g_pad)) closeController();
  pumpCoverDecodeResults();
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
    case SDLK_s: return SDL_CONTROLLER_BUTTON_X;
    case SDLK_F1: return BTN_SETTINGS;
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

// Animated themes are paced to the display while static screens sleep until an
// SDL input/worker/hotplug event arrives.  The short lifecycle timeout is only
// used to notice HOME/app shutdown requests; it is not a redraw timer.
static void waitForNextFrame(bool forceAnimation=false) {
  if(g_exitRequested || SDL_HasEvents(SDL_FIRSTEVENT,SDL_LASTEVENT)) return;
  for(;;){
    const Uint32 now=SDL_GetTicks();
    const bool recentInput=now-g_lastUiActivity<240;
    const bool animate=forceAnimation || !SDL_TICKS_PASSED(now,g_redrawUntil) || g_scrollTextActive || (g_uiAnimations&&hasAnimatedBackground()) ||
                       recentInput || g_navHeld!=0 || g_touch.active;
    if(animate&&g_presentVsync)return;
    const bool toastVisible=!g_toastMessage.empty()&&!SDL_TICKS_PASSED(now,g_toastUntil);
    int waitMilliseconds=animate?16:250;
    if(toastVisible)waitMilliseconds=std::min(waitMilliseconds,
      std::max(1,(int)(g_toastUntil-now)));
    SDL_Event event{};
    if(SDL_WaitEventTimeout(&event,waitMilliseconds)==1){g_pendingEvents.push_back(event);return;}
    if(animate)return;
    if(toastVisible&&SDL_TICKS_PASSED(SDL_GetTicks(),g_toastUntil))return;
    // The lifecycle poll does not return to the renderer, so a static screen
    // consumes no frames until an actual SDL/worker/hotplug event arrives.
    if(!appletMainLoop()){g_exitRequested=true;return;}
  }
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

// ---------------------------------------------------------------------------
// game scanning
// ---------------------------------------------------------------------------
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
static bool g_libraryHeaderFocused=false,g_libraryEmptyShown=false;
static int g_libraryHeaderSelection=1;
static std::array<float,3> g_libraryTabOpen{0,1,0};
static Uint32 g_libraryAnimationTick=0;
static float g_recentPosition=-1;
static std::array<std::string,3> g_librarySelections;
static std::array<bool,2> g_libraryTriggers{};
static constexpr size_t BACKGROUND_CACHE_LIMIT=4;
static std::string g_backgroundTarget,g_backgroundCurrent,g_backgroundPrevious;
static Uint32 g_backgroundSince=0;
static Uint64 g_coverUseSerial = 0;
static constexpr size_t COVER_CACHE_LIMIT = 64;


static Store g_recent;   // recent.ini: game key -> last-played sequence number
static const char *RECENT_INI = "sdmc:/switch/vita3k/recent.ini";

static std::string lowerLibraryText(std::string value){
  std::transform(value.begin(),value.end(),value.begin(),[](unsigned char c){return (char)std::tolower(c);});
  return value;
}

static void rebuildVisibleGames(){
  g_visibleGames.clear();
  const std::string query=lowerLibraryText(g_searchQuery);
  for(Game &game:g_games){
    bool allowed=g_libraryFilter==0 ||
      (g_libraryFilter==1&&g_favoriteGames.find(game.key)!=g_favoriteGames.end());
    if(g_libraryFilter>=2){const size_t index=(size_t)(g_libraryFilter-2);
      allowed=index<g_collections.size()&&
        g_collections[index].members.find(game.key)!=g_collections[index].members.end();}
    if(allowed&&!query.empty())allowed=lowerLibraryText(game.title).find(query)!=std::string::npos||
      lowerLibraryText(game.title_id).find(query)!=std::string::npos;
    if(g_libraryView==LibraryView::Recent&&game.played<=0)allowed=false;
    if(g_libraryView==LibraryView::Favorites&&!g_favoriteGames.count(game.key))allowed=false;
    if(allowed)g_visibleGames.push_back(&game);
  }
  if(g_libraryView==LibraryView::Recent)
    std::stable_sort(g_visibleGames.begin(),g_visibleGames.end(),[](const Game *left,const Game *right){return left->played>right->played;});
}

static Game *visibleGame(int index){
  return index>=0&&index<(int)g_visibleGames.size()?g_visibleGames[index]:nullptr;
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
  g_libraryHeaderSelection=tab;
  g_recentPosition=-1;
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

static int settingsFooterReserve();

static void applySort(){
  std::sort(g_games.begin(),g_games.end(),[](const Game &left,const Game &right){return strcasecmp(left.title.c_str(),right.title.c_str())<0;});
  rebuildVisibleGames();
}
// stamp a game as just-played (monotonic sequence; no wall clock on Switch).
static void recordPlayed(const std::string &key){
  long long seq = atoll(storeGet(g_global,"Wrapper/PlaySeq","0")) + 1;
  char b[24]; snprintf(b,sizeof(b),"%lld",seq);
  storeSet(g_global,"Wrapper/PlaySeq",b); storeSave(g_global,LAUNCHER_INI);
  storeSet(g_recent,key.c_str(),b);        storeSave(g_recent,RECENT_INI);
}

static void manageCollections(){
  int selection=0,top=0;beginScreenFx();
  for(;;){
    if(!beginUiFrame())return;
    const int count=1+(int)g_collections.size();
    const int rowH=56,start=std::max(topBarH()+34,110);
    const int visible=std::max(1,std::min(8,(SH-start-settingsFooterReserve())/rowH));
    int colX,colW,labelX,valX;listCol(&colX,&colW,&labelX,&valX);
    SDL_Event event;navRepeat();
    while(pollUiEvent(event)){
      pumpStick(event);int tx=0,ty=0;const TouchKind touch=touchFeed(event,&tx,&ty);
      if(touchScrollList(touch,selection,top,count,visible))continue;
      if(touch==TOUCH_TAP&&tx>=colX&&tx<colX+colW&&ty>=start&&ty<start+visible*rowH){
        const int index=top+(ty-start)/rowH;
        if(index<count){selection=index;SDL_Event press{};press.type=SDL_CONTROLLERBUTTONDOWN;press.cbutton.button=BTN_CONFIRM;SDL_PushEvent(&press);}
      }
      if(event.type!=SDL_CONTROLLERBUTTONDOWN)continue;
      if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_UP)selection=(selection+count-1)%count;
      else if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_DOWN)selection=(selection+1)%count;
      else if(event.cbutton.button==BTN_CONFIRM){
        if(selection==0){char name[96];if(promptText("Create collection","",name,sizeof(name))){g_collections.push_back({name,{}});selection=(int)g_collections.size();saveLibraryOrganization();}}
        else {g_libraryFilter=selection+1;g_searchQuery.clear();rebuildVisibleGames();return;}
      } else if(event.cbutton.button==SDL_CONTROLLER_BUTTON_X&&selection>0){char name[96];Collection &collection=g_collections[selection-1];
        if(promptText("Rename collection",collection.name.c_str(),name,sizeof(name))){collection.name=name;saveLibraryOrganization();}}
      else if(event.cbutton.button==SDL_CONTROLLER_BUTTON_Y&&selection>0){Collection &collection=g_collections[selection-1];
        if(confirmBox("Delete collection?",{collection.name,uiText("Games and files are not deleted.")})){g_collections.erase(g_collections.begin()+selection-1);selection=std::min(selection,(int)g_collections.size());saveLibraryOrganization();}}
      else if(event.cbutton.button==BTN_CANCEL)return;
      if(selection<top)top=selection;
      if(selection>=top+visible)top=selection-visible+1;
      top=std::max(0,std::min(top,std::max(0,count-visible)));
    }
    clearUiBackground();drawLocalizedHeader("Manage collections",nullptr);
    glassPanel(colX-12,start-10,colW+24,std::min(count,visible)*rowH+18);
    for(int row=0;row<visible&&top+row<count;row++){const int index=top+row,y=start+row*rowH;const bool current=index==selection;
      if(current){drawRowHighlight(colX,y+2,colW,rowH-4);}
      const std::string label=index==0?std::string(LauncherLocalization::Translate("Create collection")):g_collections[index-1].name;
      const int textY=y+(rowH-fontHeight(g_font))/2;
      if(current)drawScrollTextL(g_font,labelX,textY,valX-labelX,label.c_str(),COL_VAL);
      else drawText(g_font,labelX,textY,fittedText(g_font,label,valX-labelX).c_str(),COL_TXT);}
    if(count>visible){const int trackX=colX+colW+16,trackH=visible*rowH;
      fillRect(trackX,start,4,trackH,(SDL_Color){40,44,54,255});
      const int thumbH=std::max(12,trackH*visible/count),denominator=std::max(1,count-visible);
      fillRect(trackX,start+(trackH-thumbH)*top/denominator,4,thumbH,COL_SEL);}
    FootItem footer[]={{"A","Open"},{"X","Rename"},{"Y","Delete"},{"B","Back"}};
    FootItem createFooter[]={{"A","Create collection"},{"B","Back"}};
    drawFooterHints(selection>0?footer:createFooter,selection>0?4:2,SH-26);drawFadeIn();presentUi();waitForNextFrame();
  }
}

static void libraryFilterMenu(const DropdownAnchor &anchor){
  std::vector<std::string> labels={uiText("All games"),uiText("Search games"),uiText("Favorites"),uiText("Manage collections")};
  for(const Collection &collection:g_collections)labels.push_back(collection.name);
  std::vector<const char*> choices;for(const std::string &label:labels)choices.push_back(label.c_str());
  const int current = g_libraryFilter==0 ? (g_searchQuery.empty()?0:1) : g_libraryFilter+1+(g_libraryFilter>=2);
  const int selected=dropdown(anchor,choices.data(),(int)choices.size(),current);
  if(selected<0)return;
  if(selected==0){g_libraryFilter=0;g_searchQuery.clear();}
  else if(selected==1){char query[128];if(promptTextAdvanced("Search games",g_searchQuery.c_str(),query,sizeof(query),false,true)){g_searchQuery=query;g_libraryFilter=0;}}
  else if(selected==2){g_libraryFilter=1;g_searchQuery.clear();}
  else if(selected==3){manageCollections();}
  else {g_libraryFilter=selected-2;g_searchQuery.clear();}
  g_libraryView=LibraryView::All;
  rebuildVisibleGames();
}

static void editGameCollections(Game &game,const DropdownAnchor &anchor){
  std::vector<std::string> labels;
  for(const Collection &collection:g_collections)
    labels.push_back((collection.members.find(game.key)!=collection.members.end()?"[x] ":"[ ] ")+collection.name);
  labels.push_back(uiText("Manage collections"));
  std::vector<const char*> choices;for(const std::string &label:labels)choices.push_back(label.c_str());
  const int selected=dropdown(anchor,choices.data(),(int)choices.size(),-1);
  if(selected<0)return;
  if(selected==(int)labels.size()-1){manageCollections();}
  else {auto &members=g_collections[selected].members;if(!members.erase(game.key))members.insert(game.key);}
  saveLibraryOrganization();rebuildVisibleGames();
}

// param.sfo: extract a string value (TITLE / STITLE) via the binary SFO layout.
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
// Scanning never touches SDL objects or the mutable stores off the main thread.
// Results are published progressively and wake the event-driven UI.
static constexpr Uint32 LIBRARY_READY_EVENT = SDL_USEREVENT + 1;
struct LibraryScanState {
  std::atomic<bool> cancel{false};
  std::atomic<bool> complete{true};
  std::mutex mutex;
  std::deque<Game> ready;
  std::thread worker;
  bool cacheDirty=false;
  bool firstBatch=true;
  bool finalized=true;
  size_t unsortedPublished=0;
};
static LibraryScanState g_libraryScan;

static std::string metadataCacheKey(const std::string &tid,const char *field){
  return "LibraryCache/"+tid+"/"+field;
}

static void stopGameScan(){
  g_libraryScan.cancel.store(true,std::memory_order_release);
  if(g_libraryScan.worker.joinable())g_libraryScan.worker.join();
  std::lock_guard<std::mutex> lock(g_libraryScan.mutex);
  g_libraryScan.ready.clear();g_libraryScan.complete.store(true,std::memory_order_release);
}

static void startGameScan(){
  stopGameScan();
  cancelQueuedCoverDecodes();
  for(Game &game:g_games)releaseGameArtwork(game);
  g_games.clear();g_visibleGames.clear();g_coverUseSerial=0;
  g_libraryScan.cancel.store(false,std::memory_order_release);
  g_libraryScan.complete.store(false,std::memory_order_release);
  g_libraryScan.cacheDirty=false;g_libraryScan.firstBatch=true;g_libraryScan.finalized=false;g_libraryScan.unsortedPublished=0;
  Store globalSnapshot=g_global,titlesSnapshot=g_titles,recentSnapshot=g_recent;
  g_libraryScan.worker=std::thread([globalSnapshot,titlesSnapshot,recentSnapshot]() mutable {
    DIR *directory=opendir(APP_DIR);
    if(directory){
      struct dirent *entry=nullptr;
      while(!g_libraryScan.cancel.load(std::memory_order_acquire)&&(entry=readdir(directory))){
        if(entry->d_name[0]=='.')continue;
        Game game;game.title_id=entry->d_name;game.key=game.title_id;
        game.path=std::string(APP_DIR)+"/"+game.title_id;
        const std::string sfo=game.path+"/sce_sys/param.sfo";
        struct stat sfoStat{};if(stat(sfo.c_str(),&sfoStat)!=0||!S_ISREG(sfoStat.st_mode))continue;
        game.iconPath=game.path+"/sce_sys/icon0.png";
        game.metadataSize=(long long)sfoStat.st_size;game.metadataModified=(long long)sfoStat.st_mtime;
        const std::string sizeKey=metadataCacheKey(game.title_id,"Size");
        const std::string timeKey=metadataCacheKey(game.title_id,"Modified");
        const std::string titleKey=metadataCacheKey(game.title_id,"Title");
        const bool cacheValid=atoll(storeGet(globalSnapshot,sizeKey.c_str(),"-1"))==game.metadataSize&&
          atoll(storeGet(globalSnapshot,timeKey.c_str(),"-1"))==game.metadataModified;
        if(cacheValid)game.metadataTitle=storeGet(globalSnapshot,titleKey.c_str(),"");
        if(game.metadataTitle.empty()){
          game.metadataTitle=sfoString(sfo,"TITLE");
          if(game.metadataTitle.empty())game.metadataTitle=sfoString(sfo,"STITLE");
          game.metadataChanged=true;
        }
        game.title=game.metadataTitle.empty()?game.title_id:game.metadataTitle;
        const char *custom=storeGet(titlesSnapshot,game.key.c_str(),"");
        if(*custom)game.title=custom;
        std::replace(game.title.begin(),game.title.end(),'\n',' ');
        game.played=atoll(storeGet(recentSnapshot,game.key.c_str(),"0"));
        struct stat pathStat{};
        game.hasCfg=stat((std::string(GAMECFG_DIR)+"/"+game.key+".ini").c_str(),&pathStat)==0;
        {
          std::lock_guard<std::mutex> lock(g_libraryScan.mutex);
          g_libraryScan.ready.push_back(std::move(game));
        }
        SDL_Event wake{};wake.type=LIBRARY_READY_EVENT;SDL_PushEvent(&wake);
      }
      closedir(directory);
    }
    g_libraryScan.complete.store(true,std::memory_order_release);
    SDL_Event wake{};wake.type=LIBRARY_READY_EVENT;SDL_PushEvent(&wake);
  });
}

static bool pumpGameScan(){
  if(g_libraryScan.finalized)return true;
  std::deque<Game> batch;
  const size_t limit=2;
  {
    std::lock_guard<std::mutex> lock(g_libraryScan.mutex);
    while(!g_libraryScan.ready.empty()&&batch.size()<limit){batch.push_back(std::move(g_libraryScan.ready.front()));g_libraryScan.ready.pop_front();}
  }
  if(!batch.empty()){
    const size_t published=batch.size();
    g_libraryScan.firstBatch=false;
    while(!batch.empty()){
      Game game=std::move(batch.front());batch.pop_front();
      if(game.metadataChanged){
        const std::string sizeKey=metadataCacheKey(game.title_id,"Size"),timeKey=metadataCacheKey(game.title_id,"Modified"),titleKey=metadataCacheKey(game.title_id,"Title");
        storeSet(g_global,sizeKey.c_str(),std::to_string(game.metadataSize).c_str());
        storeSet(g_global,timeKey.c_str(),std::to_string(game.metadataModified).c_str());
        storeSet(g_global,titleKey.c_str(),game.metadataTitle.c_str());g_libraryScan.cacheDirty=true;
      }
      g_games.push_back(std::move(game));
    }
    g_libraryScan.unsortedPublished+=published;
    if(g_games.size()<=24||g_libraryScan.unsortedPublished>=16){
      applySort();g_libraryScan.unsortedPublished=0;
    }else rebuildVisibleGames();
  }
  bool empty=false;{std::lock_guard<std::mutex> lock(g_libraryScan.mutex);empty=g_libraryScan.ready.empty();}
  if(g_libraryScan.complete.load(std::memory_order_acquire)&&empty){
    if(g_libraryScan.worker.joinable())g_libraryScan.worker.join();
    if(g_libraryScan.cacheDirty){storeSave(g_global,LAUNCHER_INI);g_libraryScan.cacheDirty=false;}
    applySort();
    g_libraryScan.finalized=true;
    return true;
  }
  return false;
}

static std::string coverPath(const Game &g) { return std::string(COVERS_DIR) + "/" + g.key + ".png"; }

// Explicit artwork previews still use this renderer-side helper. Grid covers
// are decoded by the worker below and uploaded with a strict per-frame budget.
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

static SDL_Rect fitArtworkRect(int width,int height,const SDL_Rect &bounds){
  if(width<1||height<1||bounds.w<1||bounds.h<1) return {bounds.x,bounds.y,0,0};
  int w=bounds.w,h=std::max(1,(int)((long long)height*w/width));
  if(h>bounds.h){ h=bounds.h;w=std::max(1,(int)((long long)width*h/height)); }
  return {bounds.x+(bounds.w-w)/2,bounds.y+(bounds.h-h)/2,w,h};
}

static SDL_Texture *loadScaledTexture(const std::string &path,int width,int height,bool preserveAspect) {
  if(width<1||height<1) return nullptr;
  const float scale=g_uiScale>0.0f?g_uiScale:1.0f;
  int pixelWidth=std::max(1,(int)std::lround(width*scale));
  int pixelHeight=std::max(1,(int)std::lround(height*scale));
  SDL_Surface *source=IMG_Load(path.c_str());
  if(!source) return nullptr;
  if(preserveAspect){
    const SDL_Rect fitted=fitArtworkRect(source->w,source->h,{0,0,pixelWidth,pixelHeight});
    pixelWidth=fitted.w;pixelHeight=fitted.h;
  }
  SDL_Surface *scaled=SDL_CreateRGBSurfaceWithFormat(0,pixelWidth,pixelHeight,32,SDL_PIXELFORMAT_RGBA32);
  if(!scaled){ SDL_FreeSurface(source); return nullptr; }
  SDL_BlendMode blend=SDL_BLENDMODE_NONE;
  SDL_GetSurfaceBlendMode(source,&blend);
  SDL_SetSurfaceBlendMode(source,SDL_BLENDMODE_NONE);
  bool ok=SDL_BlitScaled(source,nullptr,scaled,nullptr)==0;
  SDL_SetSurfaceBlendMode(source,blend);
  SDL_FreeSurface(source);
  if(!ok){ SDL_FreeSurface(scaled); return nullptr; }
  SDL_Texture *texture=SDL_CreateTextureFromSurface(g_ren,scaled);
  SDL_FreeSurface(scaled);
  if(texture) SDL_SetTextureBlendMode(texture,SDL_BLENDMODE_BLEND);
  return texture;
}
static Game *findGameByKey(const std::string &key){
  const auto found=std::find_if(g_games.begin(),g_games.end(),[&](const Game &game){return game.key==key;});
  return found==g_games.end()?nullptr:&*found;
}

struct CoverDecodeJob {
  std::string key;
  bool background=false;
  std::vector<std::string> paths;
  Uint64 request=0;
  Uint64 epoch=0;
};
struct CoverDecodeResult {
  std::string key;
  bool background=false;
  Uint64 request=0;
  Uint64 epoch=0;
  int width=0,height=0;
  std::vector<Uint8> pixels;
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
  CoverDecodeResult result;result.key=job.key;result.background=job.background;result.request=job.request;result.epoch=job.epoch;
  SDL_Surface *source=nullptr;
  for(const std::string &path:job.paths){source=IMG_Load(path.c_str());if(source)break;}
  if(!source||source->w<1||source->h<1||source->w>8192||source->h>8192||
     (Uint64)source->w*(Uint64)source->h>16ull*1024*1024){
    if(source)SDL_FreeSurface(source);
    return result;
  }
  const int maxWidth=job.background?1280:360,maxHeight=job.background?720:540;
  int width=source->w,height=source->h;
  if(width>maxWidth){height=(int)((long long)height*maxWidth/width);width=maxWidth;}
  if(height>maxHeight){width=(int)((long long)width*maxHeight/height);height=maxHeight;}
  width=std::max(1,width);height=std::max(1,height);
  SDL_Surface *rgba=SDL_CreateRGBSurfaceWithFormat(0,width,height,32,SDL_PIXELFORMAT_RGBA32);
  if(!rgba){SDL_FreeSurface(source);return result;}
  SDL_BlendMode blend=SDL_BLENDMODE_NONE;SDL_GetSurfaceBlendMode(source,&blend);
  SDL_SetSurfaceBlendMode(source,SDL_BLENDMODE_NONE);
  const bool converted=SDL_BlitScaled(source,nullptr,rgba,nullptr)==0;
  SDL_SetSurfaceBlendMode(source,blend);SDL_FreeSurface(source);
  if(!converted){SDL_FreeSurface(rgba);return result;}
  const bool mustLock=SDL_MUSTLOCK(rgba);
  if(mustLock&&SDL_LockSurface(rgba)!=0){SDL_FreeSurface(rgba);return result;}
  result.pixels.resize((size_t)width*(size_t)height*4);
  for(int row=0;row<height;row++)memcpy(
      result.pixels.data()+(size_t)row*(size_t)width*4,
      (const Uint8*)rgba->pixels+(size_t)row*(size_t)rgba->pitch,(size_t)width*4);
  if(mustLock)SDL_UnlockSurface(rgba);
  SDL_FreeSurface(rgba);result.width=width;result.height=height;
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
    if(publish){SDL_Event event{};event.type=SDL_USEREVENT;event.user.code=0x434f5652;SDL_PushEvent(&event);}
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

static SDL_Texture *uploadCoverTexture(const CoverDecodeResult &result){
  if(result.width<1||result.height<1||result.pixels.empty()||!g_ren)return nullptr;
  SDL_Texture *texture=SDL_CreateTexture(g_ren,SDL_PIXELFORMAT_RGBA32,
      SDL_TEXTUREACCESS_STATIC,result.width,result.height);
  if(texture&&SDL_UpdateTexture(texture,nullptr,result.pixels.data(),result.width*4)!=0){
    SDL_DestroyTexture(texture);texture=nullptr;
  }

  if(texture)SDL_SetTextureBlendMode(texture,SDL_BLENDMODE_BLEND);
  return texture;
}

static void pumpCoverDecodeResults() {
  int uploads=0,processed=0;
  while(processed<12){
    CoverDecodeResult result;
    {
      std::lock_guard<std::mutex> lock(g_coverDecodeMutex);
      if(g_coverDecodeReady.empty())break;
      if(!g_coverDecodeReady.front().pixels.empty()&&uploads>=COVER_UPLOAD_BUDGET)break;
      result=std::move(g_coverDecodeReady.front());g_coverDecodeReady.pop_front();
    }
    g_coverDecodeCondition.notify_one();++processed;
    Game *game=findGameByKey(result.key);
    if(!game||result.epoch!=g_coverDecodeEpoch||
       (result.background?game->backgroundRequest:game->coverRequest)!=result.request)continue;
    (result.background?game->backgroundQueued:game->coverQueued)=false;
    (result.background?game->triedBackground:game->triedCover)=true;
    if(!result.pixels.empty()){
      SDL_Texture *texture=uploadCoverTexture(result);++uploads;
      if(texture){
        if(result.background) installBackground(*game,texture);
        else installCover(*game,texture);
      }
    }
  }
}

static void ensureCover(Game &g,bool priority=false) {
  if (g.cover) { touchCover(g); return; }
  queueCoverDecode(g,priority);
}
static void reloadCover(Game &g) {
  if (g.cover) { SDL_DestroyTexture(g.cover); g.cover = nullptr; }
  g.coverUse=0;g.triedCover=false;g.coverQueued=false;g.coverRequest=0;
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



// Switch software keyboard (libnx swkbd, an overlay applet). true + fills out on OK.
static bool promptTextAdvanced(const char *header, const char *initial, char *out,
                               size_t outSize, bool password, bool allowEmpty) {
  SwkbdConfig kbd;
  out[0] = 0;
  if (R_FAILED(swkbdCreate(&kbd, 0))) return false;
  if(password) swkbdConfigMakePresetPassword(&kbd);
  else swkbdConfigMakePresetDefault(&kbd);
  if (header) swkbdConfigSetHeaderText(&kbd, header);
  if (initial && *initial) swkbdConfigSetInitialText(&kbd, initial);
  swkbdConfigSetStringLenMax(&kbd, (u32)(outSize - 1));
  Result rc = swkbdShow(&kbd, out, outSize);
  swkbdClose(&kbd);
  return R_SUCCEEDED(rc) && (allowEmpty || out[0]);
}
static bool promptText(const char *header, const char *initial, char *out, size_t outSize) {
  return promptTextAdvanced(header,initial,out,outSize,false,false);
}


// ---------------------------------------------------------------------------
// generic settings screen (list). Returns when the user backs out.
// binds==true -> A on a bind row triggers press-to-bind capture.
// ---------------------------------------------------------------------------
static bool isCpuBoostOption([[maybe_unused]] const Opt &option) {
#ifdef __SWITCH2__
  return option.key && strcmp(option.key,CPU_BOOST_KEY)==0;
#else
  return false;
#endif
}

static int choiceIdx(const Opt &o) {
  const char *cur = iniGet(o.key, o.def);
  for (int i=0;i<o.nch;i++) if (!strcmp(o.ch[i].val, cur)) return i;
  return -1;
}
// Inspect the choices before translation so modes such as Off / Auto / On
// and text summaries keep their full value.
static RowSwitch optionSwitch(const Opt &option,bool enabled=true) {
  if(option.type!=OT_CHOICE || option.nch!=2) return RowSwitch::None;
  const std::string_view first = option.ch[0].label;
  const std::string_view second = option.ch[1].label;
  if(!((first=="Off" && second=="On") || (first=="On" && second=="Off")))
    return RowSwitch::None;
  const int index = choiceIdx(option);
  if(index<0) return RowSwitch::None;
  return rowSwitch(std::string_view(option.ch[index].label)=="On",enabled);
}


static bool isVulkanOnlyOption(const Opt &o) {
  if (!o.key) return false;
  return !strcmp(o.key,"memory-mapping") || !strcmp(o.key,"high-accuracy") ||
         !strcmp(o.key,"force-full-precision") ||
         !strcmp(o.key,"async-pipeline-compilation") || !strcmp(o.key,"fsr-sharpness") ||
         !strncmp(o.key,"switch-lsfg-",12);
}
// Deko3D has the options and screen filters of Vulkan
static bool hasVulkanOptions() {
  const char *backend=iniGet("backend-renderer",DEFAULT_BACKEND);
  return !strcmp(backend,"Vulkan") || !strcmp(backend,"Deko3D");
}
static bool isUnavailableVulkanOption(const Opt &o) {
  return isVulkanOnlyOption(o) && !hasVulkanOptions();
}
// a gated option is inactive (greyed, non-adjustable) while its parent is off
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
  if(o.type!=OT_STATUS && isUnavailableVulkanOption(o)) return false;
  if(o.type!=OT_STATUS && o.key && !strncmp(o.key,"switch-lsfg-",12) &&
     !lsfgDllInstalled()) return false;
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
  else if (o.type==OT_RANGE){ snprintf(out,n,"%s", iniGet(o.key,o.def)); }
  else if (o.type==OT_TEXT){
    const char *v=iniGet(o.key,o.def);
    if(!strcmp(o.key,"switch-touch-bindings")){
      const auto bindings=touch_mapping::parse_bindings(v,shouldersSwapped());
      const int count=(int)std::count_if(bindings.begin(),bindings.end(),[](const auto &b){return b.button!=touch_mapping::Button::None;});
      snprintf(out,n,"%d / %zu",count,bindings.size());
    } else if(!strcmp(o.key,"Wrapper/SteamGridDBKey"))
      snprintf(out,n,"%s",LauncherLocalization::Translate(v&&*v?"Configured":"Not configured").data());
    else snprintf(out,n,"%s", (v&&*v)?v:"(none)");
  }
  else if (o.type==OT_MULTI){
    const int count=(int)splitCsv(iniGet(o.key,o.def?o.def:"")).size();
    if(count==0) snprintf(out,n,"%s",LauncherLocalization::Translate("None").data());
    else snprintf(out,n,"%d",count);
  }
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

// A status row reports a measured fact rather than a stored value, so it paints
// its own verdict: green when the console is set up as intended, red when it is
// not. Returns false for rows that follow the normal selection colours.
static bool optValueVerdictColor(const Opt &o, SDL_Color *out) {
  if(o.type!=OT_STATUS || !o.key) return false;
  if(!strcmp(o.key,"cpu-cores")) {
#ifdef __SWITCH2__
    *out = allowedCpuCores()>=6 ? (SDL_Color){120,215,130,255} : (SDL_Color){235,125,125,255};
#else
    *out = allowedCpuCores()>=4 ? (SDL_Color){120,215,130,255} : (SDL_Color){235,125,125,255};
#endif
    return true;
  }
  if(!strcmp(o.key,"lsfg-dll")) {
    *out = lsfgDllInstalled() ? (SDL_Color){120,220,120,255} : (SDL_Color){235,125,115,255};
    return true;
  }
  return false;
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
    (option.type==OT_CHOICE||option.type==OT_RANGE||option.type==OT_TEXT||option.type==OT_MULTI);
}
static bool resetOption(const Opt &option) {
  if(!canResetOption(option))return false;
  if(g_active==&g_game) storeRemove(g_game,option.key);
  else storeSet(*g_active,option.key,option.def);
  return true;
}

struct SettingHelpEntry { const char *key; const char *kind; const char *text; };
static const SettingHelpEntry SETTING_HELP[] = {
#ifdef __SWITCH2__
  {CPU_BOOST_KEY, "Console clocks", "Keeps CPU boost active throughout the game. It raises the CPU clock and lowers the GPU clock. The quick menu can change it for the current session."},
  {GAMESHARE_PLAYER_KEY, "GameShare", "Press Minus on a game to play it with another Nintendo Switch or Switch 2 console. Shared lets both consoles drive the Vita; the other console's touch screen also reaches the front touch, and its gyro the motion. Guest only gives the controls to the other console alone, this console keeping the quick menu. The quick menu of either console can change it during play."},
#endif
  {"modules-mode","Compatibility","Controls whether Vita system modules are loaded automatically or from a manual list. Automatic is recommended for most games."},
  {"lle-modules","Compatibility","Chooses which decrypted firmware modules are loaded natively instead of being emulated. It needs Modules mode set to something other than Automatic, and installed firmware. Picking nothing in Manual mode loads no modules at all, which is usually worse than Automatic."},
  {"cpu-opt","Performance","Enables Vita3K CPU optimisations. Disable only when diagnosing a title-specific CPU emulation problem."},
  {"accurate-thread-scheduling","Compatibility","Runs the game's threads the way a PS Vita schedules them: threads left at the default CPU affinity take turns by priority instead of all running at once. Fixes games that freeze or misbehave from threads running out of order; slower, so leave it off unless a game needs it."},
#ifdef __SWITCH2__
  {"cpu-cores","Performance","How many of the console's six CPU cores this session may use. Six is correct: the emulator keeps vblank, audio and rendering on the last core, so the other five stay free for the emulated Vita and its shader compilers."},
#else
  {"cpu-cores","Performance","How many of the console's four CPU cores this session may use. Four is correct: the emulator keeps vblank, audio and rendering on the fourth core so all three others stay free for the emulated Vita. Three means the launcher was started without a shortcut, and that work has to share the game's cores. Create a shortcut from the installer to get the fourth."},
#endif
  {"file-loading-delay","Compatibility","Adds a delay to file reads for games that depend on storage timing. 0 ms disables it."},
  {"switch-lsfg-enabled","Frame generation","Prepares LSFG 2x support for this game. Open the in-game quick menu with L + R + Plus to turn generated frames on or off. It does not increase emulation speed."},
  {"switch-lsfg-flow-scale","Frame generation quality","Sets the optical-flow resolution. Quarter uses the least GPU time and memory and suits the Switch; Half keeps more motion detail and is the Switch 2 default; Full keeps the most and costs the most."},
  {"switch-lsfg-performance","Frame generation performance","Uses LSFG's lighter performance-oriented path. Disable it only when image quality matters more than GPU headroom."},
#ifdef __SWITCH2__
  {"switch-lsfg-120hz","Frame generation output","Docked, switches the TV to 120 Hz (1440p or 1080p, the TV's 120 Hz mode) while frame generation runs for a 50/60 FPS game, so it is doubled to 120 FPS. Off, the TV keeps its resolution (up to 4K) at 60 Hz and frame generation doubles 30 FPS games only."},
#endif
  {"backend-renderer","Display backend","Chooses the Switch renderer. " DEKO3D_NAME " uses the console's native graphics library and is often the fastest. Vulkan (NVK) can help with games that have graphics issues. Both support LSFG and FSR. OpenGL uses native NVC0, while Zink runs OpenGL on NVK as an additional compatibility path."},
  {"switch-gl-thread","Graphics","Runs OpenGL commands on a Mesa worker thread. Applies on next game launch."},
  {"resolution-multiplier","Graphics","Scales the Vita render resolution. Higher values sharpen the image but increase GPU and memory cost."},
  {"memory-mapping","Compatibility","Selects how Vulkan sees Vita GPU memory. External host maps the Vita's own memory straight to the GPU (fastest, default). Double buffer keeps a checked copy instead. Disabled turns mapping off entirely, which some games need."},
  {"high-accuracy","Compatibility","Uses more accurate GPU behavior for games that render incorrectly, at a possible performance cost."},
  {"force-full-precision","Compatibility","Uses full precision for Vulkan shader inputs and outputs, and the Vita's limit for very bright values. It may fix rendering errors, such as the black bike in MotoGP 14, at a performance cost."},
  {"screen-filter","Graphics","Chooses the final image scaling filter. Nearest is sharp, Bilinear is inexpensive, and advanced filters cost more GPU time."},
  {"fsr-sharpness","Graphics","Adjusts FSR sharpening: 0.0 is strongest, 2.0 is softer. The default is 0.8. Requires the FSR screen filter."},
  {"stretch_the_display_area","Graphics","Fills the whole screen instead of preserving the Vita 16:9.4 aspect. The image is distorted, and touch coordinates follow the stretched area."},
  {"v-sync","Graphics","Synchronizes presentation to the display refresh to avoid visible tearing. On drivers that expose only FIFO presentation this remains enabled by the driver."},
  {"anisotropic-filtering","Graphics","Improves texture clarity at oblique angles. Higher levels use additional GPU bandwidth."},
  {"disable-surface-sync","Performance","Skips expensive surface synchronization. The Switch default favors performance, but a game with missing or stale graphics may need it enabled."},
  {"texture-cache","Performance","Caches decoded and uploaded textures. Disabling is intended only for graphics troubleshooting."},
  {"async-pipeline-compilation","Performance","Compiles Vulkan pipelines asynchronously to reduce stalls. Newly encountered effects can appear briefly after compilation."},
  {"show-compile-shaders","Interface","Shows Vita3K's shader compilation indicator while new graphics pipelines are prepared."},
  {"shader-cache","Performance","Reuses compiled shaders between sessions to reduce later stutter. Clearing a broken cache is available from the game menu."},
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
  {"switch-rear-touch","Touch controls","Routes physical touchscreen input to the rear panel while holding the chosen button, or to both panels together. Not used with the rear preset."},
  {"switch-touch-mode","Touch controls","Rear preset maps L2/R2 and L3/R3 to the four rear corners. Custom assigns physical buttons to precise front or rear touch points. Mapped buttons replace their normal Vita button input. The rear preset is inactive in PS TV mode."},
  {"switch-touch-bindings","Touch controls","Configure up to eight touch points. Hold a mapped button to keep touching that position. The same button can press several points, including both panels. Set a point to Unassigned to disable it."},
  {"switch-button-a","Controls","Chooses which Vita face button is produced by Nintendo Switch A."},
  {"switch-button-b","Controls","Chooses which Vita face button is produced by Nintendo Switch B."},
  {"switch-button-x","Controls","Chooses which Vita face button is produced by Nintendo Switch X."},
  {"switch-button-y","Controls","Chooses which Vita face button is produced by Nintendo Switch Y."},
  {"Wrapper/Theme","Launcher appearance","Selects the XMB or Classic launcher appearance. XMB supports an animated background."},
  {"Wrapper/LauncherRotation","Launcher appearance","Rotates the complete launcher interface and touch coordinates in 90-degree steps."},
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

static void drawWrapped(TTF_Font *font,int x,int y,int maxWidth,int lineHeight,
                        int maxLines,const char *text,SDL_Color color){
  if(!font||!text||maxWidth<=0||maxLines<=0)return;
  std::string source=text,line;size_t cursor=0;int row=0;
  while(cursor<source.size()&&row<maxLines){
    while(cursor<source.size()&&source[cursor]==' ')cursor++;
    size_t end=source.find(' ',cursor);
    std::string word=source.substr(cursor,end==std::string::npos?source.size()-cursor:end-cursor);
    std::string candidate=line.empty()?word:line+" "+word;
    if(!line.empty()&&textW(font,candidate.c_str())>maxWidth){
      drawText(font,x,y+row*lineHeight,line.c_str(),color);row++;line=word;
    }else line=std::move(candidate);
    if(end==std::string::npos){cursor=source.size();break;}
    cursor=end+1;
  }
  if(row<maxLines&&!line.empty())
    drawText(font,x,y+row*lineHeight,fittedText(font,line,maxWidth).c_str(),color);
}

static void showHelpCard(const char *section,const char *title,const char *kind,
                         const std::string &description,const char *current,
                         const char *scope){
  for(;;){
    if(!beginUiFrame())return;
    SDL_Event event;
    while(pollUiEvent(event)){
      pumpStick(event);int tx=0,ty=0;
      if(touchFeed(event,&tx,&ty)==TOUCH_TAP)return;
      if(event.type==SDL_CONTROLLERBUTTONDOWN&&
         (event.cbutton.button==BTN_CONFIRM||event.cbutton.button==BTN_CANCEL||
          event.cbutton.button==BTN_SETTINGS))return;
    }
    clearUiBackground();
    const int panelWidth=std::min(SW-(g_launcherPortrait?64:120),1000);
    const int panelHeight=std::min(SH-96,500);
    const int panelX=(SW-panelWidth)/2,panelY=(SH-panelHeight)/2;
    glassPanel(panelX,panelY,panelWidth,panelHeight);
    const std::string_view shownSection=LauncherLocalization::Translate(section&&*section?section:"Settings");
    const std::string_view shownTitle=LauncherLocalization::Translate(title&&*title?title:"Setting help");
    drawText(g_font_sm,panelX+40,panelY+24,shownSection.data(),COL_DIM);
    drawText(g_font_big,panelX+40,panelY+58,
             fittedText(g_font_big,std::string(shownTitle),panelWidth-80).c_str(),COL_VAL);
    std::string metadata(LauncherLocalization::Translate(kind&&*kind?kind:"Setting"));
    if(scope&&*scope){metadata+="  |  ";metadata+=LauncherLocalization::Translate(scope);}
    drawText(g_font_sm,panelX+40,panelY+114,
             fittedText(g_font_sm,metadata,panelWidth-80).c_str(),COL_SEL);
    int bodyY=panelY+164;
    if(current&&*current){
      const std::string value=std::string(LauncherLocalization::Translate("Current:"))+" "+current;
      drawText(g_font_sm,panelX+40,panelY+146,
               fittedText(g_font_sm,value,panelWidth-80).c_str(),COL_TXT);
      bodyY=panelY+198;
    }
    fillRect(panelX+40,bodyY-18,panelWidth-80,2,(SDL_Color){70,78,92,210});
    // Help prose is exact Vita3K documentation. If a locale has no reviewed
    // translation for this exact sentence, retain the useful English text.
    const std::string_view shownDescription=LauncherLocalization::Translate(description);
    drawWrapped(g_font,panelX+40,bodyY,panelWidth-80,32,7,shownDescription.data(),COL_TXT);
    FootItem closeHints[]={{"A","Close"}};
    drawFooterHints(closeHints,1,panelY+panelHeight-50);
    drawTextC(g_font_sm,SW/2,panelY+panelHeight-24,LauncherLocalization::Translate("Touch anywhere to close").data(),COL_DIM);
    presentUi();waitForNextFrame();
  }
}

static void showOptionHelp(const char *section,const Opt &option,const char *scope){
  char value[128];optValue(option,value,sizeof(value));
  const SettingHelpEntry *help=settingHelpFor(option);
  const char *kind=help?help->kind:(option.type==OT_STATUS?"Required component":"Settings category");
  const std::string description=help?help->text:
    (option.type==OT_STATUS
      ?"Place Lossless.dll in sdmc:/config/lsfg/. The proprietary DLL is never bundled with Vita3K."
      :"Opens this Vita3K settings category.");
  showHelpCard(section,option.label,kind,description,
               option.type==OT_SUBMENU?nullptr:value,scope);
}


// --- shared UI polish: eased selection highlight + a brief screen fade-in -------
static float g_hy = -1;        // animated highlight top (settings list); <0 = snap
static Uint32 g_fxT = 0;       // screen-entry timestamp for the fade-in
static void beginScreenFx(){ g_fxT = SDL_GetTicks(); g_redrawUntil=g_fxT+220;g_libraryTriggers={};g_hy = -1; g_textScroll.clear(); g_footN=0; }
static void drawFadeIn(){
  if(!g_uiAnimations) return;
  const int D = 160; int el = (int)(SDL_GetTicks() - g_fxT);
  if (el < D) fillRect(0,0,SW,SH,(SDL_Color){0,0,0,(Uint8)(200*(D-el)/D)});
}
// top-bar height, shared by the grid header (gridLayout y0) and the settings header
static int topBarH(){ return g_launcherPortrait?120:80; }
static void drawPageHeader(const char *title,const char *eyebrow,const char *summary,const char *detail=nullptr){
  const int height=topBarH(),margin=g_launcherPortrait?24:40,left=margin;
  drawGradient({0,0,SW,height+48},{0,0,0,125},{0,0,0,0});
  const int metadataWidth=std::min(SW/3,std::max(textW(g_font_sm,summary),textW(g_font_sm,detail)));
  const int titleWidth=SW-left-margin-(metadataWidth?metadataWidth+32:0);
  drawText(g_font_caption,left,9,fittedText(g_font_caption,eyebrow?eyebrow:"",titleWidth).c_str(),COL_DIM);
  drawScrollTextL(g_font_big,left,31,titleWidth,title?title:"",COL_TXT);
  if(summary) drawTextR(g_font_sm,SW-margin,16,fittedText(g_font_sm,summary,metadataWidth).c_str(),COL_TXT);
  if(detail) drawTextR(g_font_sm,SW-margin,44,fittedText(g_font_sm,detail,metadataWidth).c_str(),COL_DIM);
}
static void drawHeader(const char *title,const char *ctx){
  drawPageHeader(title,"Vita3K",ctx);
}
static void drawLocalizedHeader(const char *title,const char *ctx){
  const std::string_view shown=LauncherLocalization::Translate(title?title:"");
  drawHeader(shown.data(),ctx);
}
static void drawSectionHeading(const char *title,int x,int y,int width){
  const std::string shown=fittedText(g_font_sm,LauncherLocalization::Translate(title).data(),width-24);
  const int height=fontHeight(g_font_sm),textWidth=textW(g_font_sm,shown.c_str());
  fillRect(x,y+4,3,height-8,COL_SEL);
  drawText(g_font_sm,x+14,y,shown.c_str(),COL_HI);
  fillRect(x+textWidth+30,y+height/2,width-textWidth-30,1,(SDL_Color){255,255,255,28});
}
// the centred settings column geometry (one source of truth for render + scroll)
static int settingsRowH(){ return g_launcherPortrait?64:44; }
static int settingsListY(){ return topBarH()+(g_launcherPortrait?28:24); }
static int settingsFooterReserve(){ return g_launcherPortrait?120:80; }
static int portraitRowInset(){ return 1; }
#define ROW_H (settingsRowH())
#define LIST_Y0 (settingsListY())
static void listCol(int *colX,int *colW,int *labelX,int *valX){
  int margin=g_launcherPortrait?32:90;
  int w=SW-margin*2;if(w>980)w=980;if(w<160)w=std::max(80,SW-24);
  *colW=w;*colX=(SW-w)/2;*labelX=*colX+(g_launcherPortrait?24:40);*valX=*colX+w-(g_launcherPortrait?24:40);
}
static int listVis(){ int v=(SH-LIST_Y0-settingsFooterReserve())/ROW_H; return v<1?1:v; }

static bool settingsRowNeedsStackedText(const char *label,const char *value,
                                        int labelX,int valX){
  if(!g_launcherPortrait)return false;
  const int gap=24;
  return textW(g_font,label)+gap+textW(g_font,value)>valX-labelX;
}

static void drawSwitch(int rightX,int centerY,int height,bool on,bool enabled) {
  const int width = height * 9 / 5;
  const int x = rightX - width;
  const int y = centerY - height / 2;
  const SDL_Color track = !enabled ? SDL_Color{44,52,62,255} :
                          on ? COL_SEL : SDL_Color{58,68,82,255};
  roundedRect(x,y,width,height,height/2,track);
  const int inset = std::max(2,height/8);
  const int knob = height - 2 * inset;
  roundedRect(on?rightX-inset-knob:x+inset,y+inset,knob,knob,knob/2,
              enabled?SDL_Color{245,250,255,255}:SDL_Color{140,150,160,255});
}

#ifdef __SWITCH2__
static void drawCpuBoostIcon(int centerX,int centerY,int size,bool on) {
  const SDL_Color chip=on?COL_SEL:COL_DIM;
  const SDL_Color bolt=on?SDL_Color{255,210,72,255}:COL_DIM;
  const int body=size*64/100;
  const int left=centerX-body/2, top=centerY-body/2;
  const int pinLength=std::max(3,size*12/100), pinWidth=std::max(2,size/16);
  for(int pin=-1;pin<=1;++pin){
    const int offset=pin*body*28/100-pinWidth/2;
    fillRect(centerX+offset,top-pinLength,pinWidth,pinLength,chip);
    fillRect(centerX+offset,top+body,pinWidth,pinLength,chip);
    fillRect(left-pinLength,centerY+offset,pinLength,pinWidth,chip);
    fillRect(left+body,centerY+offset,pinLength,pinWidth,chip);
  }
  roundedPanel(left,top,body,body,COL_PANEL,chip,std::max(3,size/10),std::max(2,size/22));

  const float scale=body*0.36f;
  const auto vertex=[&](float x,float y){
    return SDL_Vertex{{centerX+x*scale,centerY+y*scale},bolt,{0.0f,0.0f}};
  };
  const std::array<SDL_Vertex,6> vertices={
      vertex(0.22f,-1.0f),vertex(-0.58f,0.14f),vertex(0.10f,0.14f),
      vertex(-0.10f,-0.14f),vertex(0.58f,-0.14f),vertex(-0.22f,1.0f)};
  SDL_RenderGeometry(g_ren,nullptr,vertices.data(),(int)vertices.size(),nullptr,0);
}

static void drawCpuBoostCard(const Opt &option,int x,int y,int width,int height,bool focused) {
  const bool on=strcmp(iniGet(option.key,option.def),"true")==0;
  if(on)
    roundedRect(x-4,y-4,width+8,height+8,20,SDL_Color{COL_SEL.r,COL_SEL.g,COL_SEL.b,44});
  roundedPanel(x,y,width,height,focused?COL_FOCUS:COL_PANEL,
               focused?COL_SEL:SDL_Color{255,255,255,24},16,focused?3:1);

  const int iconSize=std::clamp(height-34,32,104);
  drawCpuBoostIcon(x+28+iconSize/2,y+height/2,iconSize,on);
  const int textX=x+28+iconSize+28;
  const int switchHeight=std::clamp(height*2/5,24,40);
  const int switchRight=x+width-32;
  drawSwitch(switchRight,y+height/2,switchHeight,on,true);
  const char *state=tr(on?"On":"Off");
  const int stateRight=switchRight-switchHeight*9/5-18;
  drawTextR(g_font,stateRight,y+(height-fontHeight(g_font))/2,state,on?COL_VAL:COL_DIM);

  constexpr int padding=10, lineGap=2;
  TTF_Font *titleFont=g_font, *detailFont=g_font_caption;
  for(const auto &fonts:{std::pair{g_font_big,g_font_sm},std::pair{g_font,g_font_sm},
                         std::pair{g_font,g_font_caption}}){
    if(fontHeight(fonts.first)+lineGap+fontHeight(fonts.second)<=height-2*padding){
      titleFont=fonts.first;
      detailFont=fonts.second;
      break;
    }
  }
  const int titleY=y+(height-fontHeight(titleFont)-lineGap-fontHeight(detailFont))/2;
  const int textWidth=stateRight-textW(g_font,state)-textX-16;
  drawText(titleFont,textX,titleY,fittedText(titleFont,tr(option.label),textWidth).c_str(),
           focused?COL_VAL:COL_TXT);
  drawText(detailFont,textX,titleY+fontHeight(titleFont)+lineGap,
           fittedText(detailFont,tr("Higher CPU clock, lower GPU clock"),textWidth).c_str(),COL_DIM);
}
#endif

static void drawSettingsRowText(const char *label,const char *value,
                                int slotY,int colW,int labelX,int valX,
                                bool current,SDL_Color labelColor,
                                SDL_Color valueColor,bool scrollValue=false,
                                int rowHeight=0,RowSwitch toggle=RowSwitch::None){
  const int actualRowHeight=rowHeight>0?rowHeight:settingsRowH();
  if(!current)fillRect(labelX,slotY+actualRowHeight-1,valX-labelX,1,(SDL_Color){255,255,255,10});
  if(toggle==RowSwitch::None && settingsRowNeedsStackedText(label,value,labelX,valX)){
    const int maxWidth=std::max(40,valX-labelX);
    const int labelHeight=fontHeight(g_font),valueHeight=fontHeight(g_font_sm),gap=3;
    const int labelY=slotY+(actualRowHeight-labelHeight-gap-valueHeight)/2;
    if(current)drawScrollTextL(g_font,labelX,labelY,maxWidth,label,labelColor);
    else drawText(g_font,labelX,labelY,fittedText(g_font,label,maxWidth).c_str(),labelColor);
    drawScrollTextR(g_font_sm,valX,labelY+labelHeight+gap,maxWidth,value,valueColor);
    return;
  }
  const bool submenu=value&&strcmp(value,">")==0;
  const int switchHeight=std::min(22,actualRowHeight-12);
  const int valueWidth=submenu?16:toggle!=RowSwitch::None?switchHeight*9/5:std::min(textW(g_font_sm,value),colW/2-32);
  const int labelWidth=std::max(40,valX-labelX-valueWidth-24);
  const int y=slotY+(actualRowHeight-fontHeight(g_font))/2;
  if(current)drawScrollTextL(g_font,labelX,y,labelWidth,label,labelColor);
  else drawText(g_font,labelX,y,fittedText(g_font,label,labelWidth).c_str(),labelColor);
  if(submenu){
    const int cy=slotY+actualRowHeight/2;
    SDL_SetRenderDrawColor(g_ren,valueColor.r,valueColor.g,valueColor.b,valueColor.a);
    SDL_RenderDrawLine(g_ren,valX-10,cy-6,valX-4,cy);
    SDL_RenderDrawLine(g_ren,valX-4,cy,valX-10,cy+6);
  }else if(toggle!=RowSwitch::None){
    const bool on=toggle==RowSwitch::On || toggle==RowSwitch::DisabledOn;
    const bool enabled=toggle==RowSwitch::On || toggle==RowSwitch::Off;
    drawSwitch(valX,slotY+actualRowHeight/2,switchHeight,on,enabled);
  }else{
    const int valueY=slotY+(actualRowHeight-fontHeight(g_font_sm))/2;
    if(scrollValue)drawScrollTextR(g_font_sm,valX,valueY,colW/2-32,value,valueColor);
    else drawTextR(g_font_sm,valX,valueY,fittedText(g_font_sm,value?value:"",colW/2-32).c_str(),valueColor);
  }
}

static int settingsRowSpan(const Opt &option) {
  return isCpuBoostOption(option)?2:1;
}

static int settingsRowY(const Screen &screen,int top,int index) {
  const int extraSlot=(top==0 && index>0)?settingsRowSpan(screen.opts[0])-1:0;
  return settingsListY()+(index-top+extraSlot)*settingsRowH();
}

static int settingsVisibleRows(const Screen &screen,int top) {
  return std::max(1,listVis()-(top==0?settingsRowSpan(screen.opts[0])-1:0));
}

static int settingsTopForSelection(const Screen &screen,int selection,int top) {
  top=std::min(selection,std::clamp(top,0,std::max(0,screen.n-listVis())));
  if(selection>=top+settingsVisibleRows(screen,top))
    return std::max(1,selection-listVis()+1);
  return top;
}

static DropdownAnchor settingsDropdownAnchor(int rowY,int rowHeight,std::function<void()> drawPage) {
  int colX,colW,labelX,valX;
  listCol(&colX,&colW,&labelX,&valX);
  return {{colX,rowY,colW,rowHeight},std::move(drawPage)};
}

static void renderSettings(const Screen &S,int sel,int top,const char *ctx){
  clearUiBackground();
  drawLocalizedHeader(S.title, ctx);
  int colX,colW,labelX,valX; listCol(&colX,&colW,&labelX,&valX);
  const int vis=settingsVisibleRows(S,top);
  const bool showCard=top==0 && isCpuBoostOption(S.opts[0]);
  const int first=top+(showCard?1:0);
  const int last=std::min(top+vis,S.n);
  if(first<last)
    glassPanel(colX-12,settingsRowY(S,top,first)-10,colW+24,(last-first)*ROW_H+18);
  const int rowInset=g_launcherPortrait?portraitRowInset():1;
  const float target=(float)(settingsRowY(S,top,sel)+rowInset);
  const bool cardFocused=showCard && sel==0;
  g_hy=(!g_uiAnimations || g_hy<0 || cardFocused)?target:g_hy+(target-g_hy)*0.30f;
  if(!cardFocused)
    drawRowHighlight(colX,(int)g_hy,colW,ROW_H-rowInset*2);
#ifdef __SWITCH2__
  if(showCard)
    drawCpuBoostCard(S.opts[0],colX-12,LIST_Y0-6,colW+24,ROW_H*2-12,cardFocused);
#endif
  for(int i=first;i<last;++i){
    const int slotY=settingsRowY(S,top,i);
    const bool cur=i==sel;
    const bool en=optEnabled(S.opts[i]);
    SDL_Color lc = !en?(SDL_Color){92,98,110,255}:(cur?COL_VAL:COL_TXT);
    SDL_Color vc = !en?(SDL_Color){92,98,110,255}:(cur?COL_VAL:COL_DIM);
    SDL_Color verdict; if(optValueVerdictColor(S.opts[i],&verdict)) vc=verdict;
    char v[96]; optValue(S.opts[i],v,sizeof(v));
    const std::string_view label=LauncherLocalization::Translate(S.opts[i].label);
    drawSettingsRowText(label.data(),v,slotY,colW,labelX,valX,cur,lc,vc,false,0,optionSwitch(S.opts[i],en));
  }
  const bool hasCard=isCpuBoostOption(S.opts[0]);
  const int slots=S.n+(hasCard?1:0);
  const int firstSlot=top+(hasCard&&top>0?1:0);
  if(slots>listVis()){
    const int trackH=listVis()*ROW_H, trackX=colX+colW+16, trackY=LIST_Y0-2;
    const int thumbH=trackH*listVis()/slots;
    fillRect(trackX,trackY,4,trackH,SDL_Color{40,44,54,255});
    fillRect(trackX,trackY+(trackH-thumbH)*firstSlot/(slots-listVis()),4,thumbH,COL_SEL);
  }
  FootItem helpFooter[6]{};int hintCount=0;
  const Opt &option=S.opts[sel];
  if(optEnabled(option)){
    if(option.type==OT_SUBMENU)helpFooter[hintCount++]={"A","Open"};
    else if(option.type==OT_TEXT||option.type==OT_MULTI)helpFooter[hintCount++]={"A","Edit"};
    else if(option.type==OT_CHOICE||option.type==OT_RANGE){
      helpFooter[hintCount++]={"Left / Right","Change"};
      helpFooter[hintCount++]={"A",option.type==OT_CHOICE&&option.nch>2?"Select":"Change"};
    }
  }
  helpFooter[hintCount++]={"X","Help"};
  if(canResetOption(option))helpFooter[hintCount++]={"Y","Reset"};
  helpFooter[hintCount++]={"B","Back"};
  drawFooterHints(helpFooter,hintCount,SH-26);
  drawFadeIn();
}

static int dropdown(const DropdownAnchor &anchor,const char *const *labels,int count,
                           int current,bool localizeChoices) {
  constexpr int itemHeight = 40;
  constexpr int padding = 8;
  constexpr int textInset = 20;
  constexpr int markSpace = 28;
  constexpr int maxVisible = 8;
  const int screenWidth=SW, screenHeight=SH;
  const SDL_Rect &row = anchor.row;
  const auto label = [&](int index) { return localizeChoices?tr(labels[index]):labels[index]; };
  int widest = 0;
  for(int index=0;index<count;++index)
    widest = std::max(widest,textW(g_font,label(index)));
  const int width = std::clamp(widest + textInset * 2 + markSpace,
                               220,std::max(220,row.w/2));
  const int x = std::clamp(row.x + row.w - width,8,std::max(8,SW - width - 8));
  const int spaceBelow = SH - settingsFooterReserve() - (row.y + row.h) - 4;
  const int spaceAbove = row.y - topBarH() - 4;
  const int wanted = std::min(count,maxVisible) * itemHeight + 2 * padding;
  const bool below = spaceBelow >= wanted || spaceBelow >= spaceAbove;
  const int visible = std::clamp(((below?spaceBelow:spaceAbove)-2*padding)/itemHeight,
                                 1,std::min(count,maxVisible));
  const int height = visible * itemHeight + 2 * padding;
  const int y = std::clamp(below?row.y+row.h+2:row.y-height-2,8,std::max(8,SH-height-8));
  int selection = std::clamp(current,0,count-1);
  int top = std::clamp(selection-visible/2,0,std::max(0,count-visible));

  while(beginUiFrame()){
    SDL_Event event;
    navRepeat();
    while(pollUiEvent(event)){
      pumpStick(event);
      int touchX=0,touchY=0;
      if(SW!=screenWidth || SH!=screenHeight) return -1;
      const TouchKind touch = touchFeed(event,&touchX,&touchY);
      if(touchScrollList(touch,selection,top,count,visible)) continue;
      if(touch==TOUCH_TAP){
        if(touchX<x || touchX>=x+width || touchY<y+padding || touchY>=y+height-padding)
          return -1;
        const int item = top+(touchY-y-padding)/itemHeight;
        return item;
      }
      if(event.type==SDL_CONTROLLERBUTTONDOWN){
        switch(event.cbutton.button){
          case SDL_CONTROLLER_BUTTON_DPAD_UP: selection=(selection+count-1)%count; break;
          case SDL_CONTROLLER_BUTTON_DPAD_DOWN: selection=(selection+1)%count; break;
          case BTN_CONFIRM: return selection;
          case BTN_CANCEL: return -1;
        }
      } else if(event.type==SDL_KEYDOWN){
        if(event.key.keysym.sym==SDLK_RETURN) return selection;
        if(event.key.keysym.sym==SDLK_ESCAPE) return -1;
      }
      if(selection<top) top=selection;
      if(selection>=top+visible) top=selection-visible+1;
    }

    if(SW!=screenWidth || SH!=screenHeight) return -1;
    anchor.drawPage();
    fillRect(0,0,SW,SH,SDL_Color{0,0,0,70});
    roundedRect(x+3,y+6,width,height,14,SDL_Color{0,0,0,110});
    roundedPanel(x,y,width,height,COL_PANEL,COL_SEL,14,2);
    for(int item=0;item<visible;++item){
      const int index=top+item;
      const int itemY=y+padding+item*itemHeight;
      const bool selected=index==selection;
      if(selected) roundedRect(x+6,itemY+2,width-12,itemHeight-4,8,COL_FOCUS);
      drawText(g_font,x+textInset,itemY+(itemHeight-fontHeight(g_font))/2,
               fittedText(g_font,label(index),width-textInset*2-markSpace).c_str(),
               selected?COL_VAL:COL_TXT);
      if(index==current)
        roundedRect(x+width-textInset-10,itemY+itemHeight/2-5,10,10,5,COL_SEL);
    }
    if(count>visible){
      const int trackHeight=visible*itemHeight;
      const int thumbHeight=std::max(12,trackHeight*visible/count);
      fillRect(x+width-7,y+padding,3,trackHeight,COL_CARD);
      fillRect(x+width-7,y+padding+(trackHeight-thumbHeight)*top/(count-visible),
               3,thumbHeight,COL_SEL);
    }
    presentUi();
    waitForNextFrame();
  }
  return -1;
}

static int choicePanel(const char *title,const char *const *labels,int n) {
  if(n<1)return -1;
  int sel=0,top=0;
  const int rowH=settingsRowH()+8,vis=std::min(n,std::max(1,(SH-240)/rowH));
  const int pw=std::min(900,SW-64),ph=140+vis*rowH,px=(SW-pw)/2,py=(SH-ph)/2,ly=py+80;
  beginScreenFx();
  for(;;){
    if(!beginUiFrame())return -1;
    SDL_Event event;navRepeat();
    while(pollUiEvent(event)){
      pumpStick(event);int tx=0,ty=0;const TouchKind touch=touchFeed(event,&tx,&ty);
      if(touchScrollList(touch,sel,top,n,vis))continue;
      if(touch==TOUCH_TAP&&tx>=px+8&&tx<px+pw-8){
        for(int row=0;row<vis&&top+row<n;row++)if(ty>=ly+row*rowH&&ty<ly+(row+1)*rowH)return top+row;
      }
      if(event.type!=SDL_CONTROLLERBUTTONDOWN)continue;
      switch(event.cbutton.button){
        case SDL_CONTROLLER_BUTTON_DPAD_UP:sel=(sel+n-1)%n;break;
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN:sel=(sel+1)%n;break;
        case BTN_CONFIRM:return sel;
        case BTN_CANCEL:return -1;
      }
      if(sel<top)top=sel;
      if(sel>=top+vis)top=sel-vis+1;
    }
    clearUiBackground();glassPanel(px,py,pw,ph);
    const std::string_view heading=LauncherLocalization::Translate(title);
    drawScrollTextL(g_font_big,px+28,py+22,pw-56,heading.data(),COL_TXT);
    fillRect(px+28,py+66,pw-56,1,(SDL_Color){255,255,255,24});
    for(int row=0;row<vis&&top+row<n;row++){
      const int index=top+row,y=ly+row*rowH;const bool current=index==sel;
      if(current)drawRowHighlight(px+8,y,pw-16,rowH-4);
      const std::string_view label=LauncherLocalization::Translate(labels[index]);
      const int textY=y+(rowH-fontHeight(g_font))/2;
      if(current)drawScrollTextL(g_font,px+32,textY,pw-76,label.data(),COL_VAL);
      else drawText(g_font,px+32,textY,fittedText(g_font,std::string(label),pw-76).c_str(),COL_TXT);
    }
    if(n>vis){const int height=vis*rowH,thumb=std::max(12,height*vis/n);
      fillRect(px+pw-18,ly,3,height,COL_CARD);fillRect(px+pw-18,ly+(height-thumb)*top/(n-vis),3,thumb,COL_SEL);}
    FootItem footer[]={{"A","Select"},{"B","Back"}};
    drawFooterHints(footer,2,py+ph-28);
    drawFadeIn();presentUi();waitForNextFrame();
  }
}
// ---------------------------------------------------------------------------
// LLE module picker
// ---------------------------------------------------------------------------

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

// Decrypted firmware modules the emulator can load. Vita3K matches the stem of
// vs0:sys/external/<name>.suprx case-sensitively, so the names are reported
// exactly as they sit on disk and the .suprx test is lower-case only, mirroring
// config::get_modules_list.
static std::vector<std::string> installedModules(){
  std::vector<std::string> names;
  DIR *dir=opendir(MODULES_DIR);
  if(!dir) return names;
  while(dirent *entry=readdir(dir)){
    const std::string name=entry->d_name;
    if(name.size()<=6||name.compare(name.size()-6,6,".suprx")!=0) continue;
    const std::string stem=name.substr(0,name.size()-6);
    // A comma or a quote would corrupt the stored list or the emitted YAML.
    if(stem.empty()||stem.find_first_of(",\"\r\n")!=std::string::npos) continue;
    names.push_back(stem);
  }
  closedir(dir);
  std::sort(names.begin(),names.end());
  return names;
}

// Multi-select over those modules. A toggles, Y clears, B applies and closes.
static void moduleListPicker(const Opt &option){
  const std::vector<std::string> modules=installedModules();
  if(modules.empty()){
    modalMessageStatic("Manual module list",
      {"No decrypted modules were found.",
       "Install Vita firmware from Library & storage first."});
    return;
  }

  std::vector<std::string> chosen=splitCsv(iniGet(option.key,option.def?option.def:""));
  std::vector<char> enabled(modules.size(),0);
  for(size_t i=0;i<modules.size();i++)
    enabled[i]=std::find(chosen.begin(),chosen.end(),modules[i])!=chosen.end()?1:0;
  // Entries whose .suprx is gone would otherwise be dropped silently on save.
  // Names saved earlier whose .suprx is no longer installed. They are preserved
  // across edits so removing a module temporarily does not silently drop it.
  std::vector<std::string> missing;
  for(const std::string &name:chosen)
    if(std::find(modules.begin(),modules.end(),name)==modules.end()) missing.push_back(name);

  const int count=(int)modules.size();
  int sel=0,top=0;
  const int rowH=52;
  int vis=(SH-200)/rowH; if(vis<1)vis=1; if(vis>count)vis=count;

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
      pumpStick(event);
      { int tx=0,ty=0; TouchKind touch=touchFeed(event,&tx,&ty);
        if(touchScrollList(touch,sel,top,count,vis)) continue;
        if(touch==TOUCH_TAP){
          const int pw=SW>760?760:SW-160,px=(SW-pw)/2,ly=(SH-(90+vis*rowH))/2+70;
          for(int r=0;r<vis&&top+r<count;r++){
            const int y=ly+r*rowH;
            if(ty>=y&&ty<y+rowH&&tx>=px&&tx<px+pw){ sel=top+r; enabled[sel]=!enabled[sel]; break; }
          }
          continue;
        } }
      if(event.type!=SDL_CONTROLLERBUTTONDOWN) continue;
      switch(event.cbutton.button){
        case SDL_CONTROLLER_BUTTON_DPAD_UP:   sel=(sel+count-1)%count; break;
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN: sel=(sel+1)%count;       break;
        case BTN_CONFIRM: enabled[sel]=!enabled[sel]; break;
        case SDL_CONTROLLER_BUTTON_X:   // Nintendo Y, as the footer shows
          std::fill(enabled.begin(),enabled.end(),0);
          missing.clear();              // otherwise "clear all" cannot drop stale names
          break;
        case BTN_CANCEL: apply(); return;
      }
      if(sel<top) top=sel;
      if(sel>=top+vis) top=sel-vis+1;
      if(top<0) top=0;
    }

    clearUiBackground();
    const int pw=SW>760?760:SW-160,ph=90+vis*rowH,px=(SW-pw)/2,py=(SH-ph)/2;
    glassPanel(px,py,pw,ph);
    int active=0; for(char c:enabled) active+=c?1:0;
    char header[96];
    snprintf(header,sizeof(header),"%s  (%d)",
      LauncherLocalization::Translate("Manual module list").data(),active+(int)missing.size());
    drawTextC(g_font_big,SW/2,py+18,header,COL_VAL);
    const int ly=py+70;
    for(int r=0;r<vis&&top+r<count;r++){
      const int i=top+r,y=ly+r*rowH; const bool cur=(i==sel);
      if(cur){ drawRowHighlight(px+8,y,pw-16,rowH-4); }
      const int box=20,bx=px+30,by=y+(rowH-4-box)/2;
      roundedPanel(bx,by,box,box,COL_CARD,cur?COL_SEL:COL_DIM,4,2);
      if(enabled[i])roundedRect(bx+5,by+5,box-10,box-10,2,COL_VAL);
      drawText(g_font,px+70,y+(rowH-fontHeight(g_font))/2,modules[i].c_str(),cur?COL_VAL:COL_TXT);
    }
    if(count>vis){
      const int trH=vis*rowH,trX=px+pw-12,trY=ly;
      fillRect(trX,trY,4,trH,(SDL_Color){40,44,54,255});
      const int thH=trH*vis/count,dn=(count-vis>0?count-vis:1);
      fillRect(trX,trY+(trH-thH)*top/dn,4,thH,COL_SEL);
    }
    FootItem footer[]={{"A","Toggle"},{"Y","Clear all"},{"B","Done"}};
    drawFooterHints(footer,3,SH-26);
    drawFadeIn(); presentUi(); waitForNextFrame();
  }
}

// Open the dropdown for an OT_CHOICE option and store the chosen value.
static void optChoosePopup(const Opt &o,const DropdownAnchor &anchor) {
  if(o.type!=OT_CHOICE || o.nch<=0) return;
  std::vector<const char*> labels;
  labels.reserve(o.nch);
  const Choice *choices=optChoices(o);
  for(int i=0;i<o.nch;++i)
    labels.push_back(choices[i].label);
  const int idx=dropdown(anchor,labels.data(),o.nch,choiceIdx(o),true);
  if(idx>=0)
    iniSet(o.key,o.ch[idx].val);
}

static const char *const TOUCH_BUTTON_LABELS[] = {
  "Unassigned", "A", "B", "X", "Y", "L", "R", "ZL", "ZR",
  "Left stick click", "Right stick click", "D-pad up", "D-pad down", "D-pad left", "D-pad right", "+", "-"
};
static_assert(std::size(TOUCH_BUTTON_LABELS)==static_cast<size_t>(touch_mapping::Button::Count));

static void editTouchPoints(const char *ctx){
  using namespace touch_mapping;
  Bindings bindings=parse_bindings(iniGet("switch-touch-bindings",""),shouldersSwapped());
  int selected=0;
  bool dragging=false;
  SDL_FingerID dragFinger=0;
  float remainderX=0.f,remainderY=0.f;
  Uint32 lastTick=SDL_GetTicks();
  const FootItem footer[]={{"L/R","Point"},{"D-pad","Move"},{"X","Button"},{"Y","Panel"},
                           {"+","Reset"},{"A","Save"},{"B","Cancel"}};
  const int margin=g_launcherPortrait?32:40,gap=24;
  const int bodyY=topBarH()+24;
  const int bodyH=SH-bodyY-measureFooter(footer,7).height-44;
  const SDL_Rect list={margin,bodyY,g_launcherPortrait?SW-2*margin:300,
    g_launcherPortrait?278:bodyH};
  const SDL_Rect detail=g_launcherPortrait
    ? SDL_Rect{margin,list.y+list.h+gap,list.w,bodyH-list.h-gap}
    : SDL_Rect{list.x+list.w+gap,bodyY,SW-list.x-list.w-gap-margin,bodyH};
  const int rowH=(list.h-48)/(g_launcherPortrait?4:8);
  const int columnW=(list.w-16)/(g_launcherPortrait?2:1);
  const auto rowRect=[&](int i){return SDL_Rect{list.x+8+(g_launcherPortrait?i/4:0)*columnW,
    list.y+42+(g_launcherPortrait?i%4:i)*rowH,columnW,rowH};};
  const SDL_Rect buttonField{detail.x+16,detail.y+14,(detail.w-40)/2,58};
  const SDL_Rect panelField{buttonField.x+buttonField.w+8,buttonField.y,buttonField.w,58};
  const int previewH=std::min(detail.h-144,(detail.w-48)*1088/1920);
  const int previewW=previewH*1920/1088;
  const SDL_Rect preview{detail.x+(detail.w-previewW)/2,detail.y+86,previewW,previewH};
  const auto contains=[](const SDL_Rect &r,int x,int y){return x>=r.x&&x<r.x+r.w&&y>=r.y&&y<r.y+r.h;};
  const auto pointPosition=[&](const Binding &b){return SDL_Point{
    preview.x+b.x*(preview.w-1)/max_x,preview.y+b.y*(preview.h-1)/max_y(Panel::Front)};};
  const auto setPosition=[&](int x,int y){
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
  const auto drawPage = [&] {
    clearUiBackground();drawLocalizedHeader("Touch points",ctx);
    glassPanel(list.x,list.y,list.w,list.h);glassPanel(detail.x,detail.y,detail.w,detail.h);
    drawSectionHeading("Touch points",list.x+20,list.y+10,list.w-40);
    for(int i=0;i<(int)bindings.size();i++){
      const SDL_Rect row=rowRect(i);const auto &b=bindings[i];
      if(i==selected)drawRowHighlight(row.x,row.y,row.w,row.h-2);
      char label[128];snprintf(label,sizeof(label),"%d   %s",i+1,tr(TOUCH_BUTTON_LABELS[static_cast<size_t>(b.button)]));
      drawText(g_font_sm,row.x+14,row.y+2,fittedText(g_font_sm,label,row.w-28).c_str(),i==selected?COL_VAL:COL_TXT);
      if(b.button!=Button::None){
        snprintf(label,sizeof(label),"%s  %d, %d",tr(b.panel==Panel::Front?"Front touch":"Rear touch"),b.x,b.y);
        drawText(g_font_caption,row.x+14,row.y+fontHeight(g_font_sm)+2,
          fittedText(g_font_caption,label,row.w-28).c_str(),COL_DIM);
      }
    }
    const auto &current=bindings[selected];
    drawButtonPanel(buttonField.x,buttonField.y,buttonField.w,buttonField.h,false);
    drawButtonPanel(panelField.x,panelField.y,panelField.w,panelField.h,false);
    drawText(g_font_caption,buttonField.x+12,buttonField.y+5,tr("Button"),COL_DIM);
    drawText(g_font_sm,buttonField.x+12,buttonField.y+24,
      fittedText(g_font_sm,tr(TOUCH_BUTTON_LABELS[static_cast<size_t>(current.button)]),buttonField.w-24).c_str(),COL_VAL);
    drawText(g_font_caption,panelField.x+12,panelField.y+5,tr("Panel"),COL_DIM);
    drawText(g_font_sm,panelField.x+12,panelField.y+24,tr(current.panel==Panel::Front?"Front touch":"Rear touch"),COL_VAL);
    roundedPanel(preview.x-2,preview.y-2,preview.w+4,preview.h+4,COL_CARD,COL_DIM,8);
    if(current.panel==Panel::Rear){
      const int top=preview.h*min_y(Panel::Rear)/max_y(Panel::Front);
      const int bottom=preview.h*max_y(Panel::Rear)/max_y(Panel::Front);
      fillRect(preview.x,preview.y,preview.w,top,{0,0,0,100});
      fillRect(preview.x,preview.y+bottom,preview.w,preview.h-bottom,{0,0,0,100});
    }
    for(int i=1;i<4;i++){
      fillRect(preview.x+preview.w*i/4,preview.y,1,preview.h,{255,255,255,24});
      fillRect(preview.x,preview.y+preview.h*i/4,preview.w,1,{255,255,255,24});
    }
    const auto drawPoint=[&](int i){
      const auto &b=bindings[i];
      if(b.panel!=current.panel||(b.button==Button::None&&i!=selected))return;
      const SDL_Point p=pointPosition(b);const bool active=i==selected;
      fillCircle(p.x,p.y,active?15:12,active?COL_SEL:COL_DIM);
      char label[16];snprintf(label,sizeof(label),"%d",i+1);
      drawTextC(g_font_caption,p.x,p.y-fontHeight(g_font_caption)/2,label,{8,14,24,255});
    };
    for(int i=0;i<(int)bindings.size();i++)if(i!=selected)drawPoint(i);
    drawPoint(selected);
    char coordinates[80];snprintf(coordinates,sizeof(coordinates),"X: %d / %d    Y: %d / %d",current.x,max_x,current.y,max_y(current.panel));
    drawTextC(g_font_sm,detail.x+detail.w/2,preview.y+preview.h+12,coordinates,COL_VAL);
    drawTextC(g_font_caption,detail.x+detail.w/2,preview.y+preview.h+40,
      tr("D-pad: 1 pixel / Left stick: move faster"),COL_DIM);
    drawFooterHints(footer,7,SH-26);drawFadeIn();
  };
  const auto chooseButton=[&]{
    const int choice=dropdown({buttonField,drawPage},TOUCH_BUTTON_LABELS,(int)std::size(TOUCH_BUTTON_LABELS),
      static_cast<int>(bindings[selected].button),true);
    if(choice>=0)bindings[selected].button=static_cast<Button>(choice);
    lastTick=SDL_GetTicks();g_touch={};
  };
  g_touch={};beginScreenFx();
  for(;;){
    if(!beginUiFrame())return;
    SDL_Event event;navRepeat(false);
    while(pollUiEvent(event)){
      if(event.type==SDL_FINGERDOWN||event.type==SDL_FINGERMOTION||event.type==SDL_FINGERUP){
        float ux=0.f,uy=0.f;touchUiPoint(event.tfinger.x,event.tfinger.y,ux,uy);
        const int x=(int)ux,y=(int)uy;
        if(event.type==SDL_FINGERDOWN&&!dragging&&contains(preview,x,y)){
          int nearest=-1,distance=24*24;
          for(int i=0;i<(int)bindings.size();i++){
            if(bindings[i].button==Button::None||bindings[i].panel!=bindings[selected].panel)continue;
            const SDL_Point p=pointPosition(bindings[i]);
            const int d=(x-p.x)*(x-p.x)+(y-p.y)*(y-p.y);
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
        if(contains(buttonField,x,y))chooseButton();
        else if(contains(panelField,x,y))changePanel();
        else for(int i=0;i<(int)bindings.size();i++)if(contains(rowRect(i),x,y)){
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
        case BTN_SETTINGS:chooseButton();break;
        case SDL_CONTROLLER_BUTTON_X:changePanel();break;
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
    drawPage();
    presentUi();waitForNextFrame(moving);
  }
}

static int s_setSel[2][SCR_COUNT]{}, s_setTop[2][SCR_COUNT]{};   // per-screen position, remembered across re-entry
static void runSettings(int scr, SDL_GameController *pad, const char *ctx) {
  Screen S=g_screens[scr];
  std::vector<Opt> options;
  std::string shownBackend;
  const int scope=g_active==&g_global?0:1;
  int &savedSelection=s_setSel[scope][scr];
  int &savedTop=s_setTop[scope][scr];
  int sel=savedSelection,top=savedTop;
  auto refreshOptions=[&]{
    const char *backend=iniGet("backend-renderer",DEFAULT_BACKEND);
    if(!options.empty() && shownBackend==backend) return;
    const char *selectedKey=!options.empty() && sel>=0 && sel<S.n?S.opts[sel].key:nullptr;
    shownBackend=backend;
    options.clear();
    const Screen &source=g_screens[scr];
    for(int i=0;i<source.n;i++){
      const Opt &o=source.opts[i];
      if(g_active!=&g_global && isCpuBoostOption(o)) continue;
      if(o.key && !strcmp(o.key,"switch-gl-thread") &&
         shownBackend!="OpenGL" && shownBackend!="Zink") continue;
      options.push_back(o);
    }
    S.opts=options.data(); S.n=(int)options.size();
    if(selectedKey) for(int i=0;i<S.n;i++)
      if(S.opts[i].key && !strcmp(S.opts[i].key,selectedKey)){sel=i;break;}
    sel=std::clamp(sel,0,S.n-1);
    top=settingsTopForSelection(S,sel,top);
  };
  refreshOptions();
  if(sel<0||sel>=S.n) sel=0;
  if(top<0||top>=S.n) top=0;
  while(sel<S.n-1 && !optEnabled(S.opts[sel])) sel++;   // start on the first enabled row
  auto nav=[&](int dir){ for(int k=0;k<S.n;k++){ sel=(sel+dir+S.n)%S.n; if(optEnabled(S.opts[sel])) break; } };
  top=settingsTopForSelection(S,sel,top);
  beginScreenFx();
  for(;;){
    if (!beginUiFrame()) return;
    SDL_Event e;
    navRepeat();
    while(pollUiEvent(e)){
      refreshOptions();
      pumpStick(e);
      { int tx=0,ty=0; TouchKind tk=touchFeed(e,&tx,&ty);              // touchscreen
        int visible=settingsVisibleRows(S,top);
        if(touchScrollList(tk,sel,top,S.n,visible)){ top=settingsTopForSelection(S,sel,top); savedSelection=sel; savedTop=top; continue; }
        if(tk==TOUCH_SWIPE_L){ optAdjust(S.opts[sel],-1); continue; }
        if(tk==TOUCH_SWIPE_R){ optAdjust(S.opts[sel],+1); continue; }
        if(tk==TOUCH_TAP){
          if(ty<topBarH() || ty>=SH-40){ return; }                     // tap the title bar or bottom = back
          int colX,colW,labelX,valX; listCol(&colX,&colW,&labelX,&valX); int vis=settingsVisibleRows(S,top);
          for(int r=0;r<vis && top+r<S.n;r++){
            const int ni=top+r, y=settingsRowY(S,top,ni);
            const int span=settingsRowSpan(S.opts[ni]);
            if(ty>=y && ty<y+span*ROW_H){ if(optEnabled(S.opts[ni])){ sel=ni;
              if(tx>=colX+colW/2 || (span==2 && tx>=colX && tx<colX+colW)){ SDL_Event a; memset(&a,0,sizeof(a)); a.type=SDL_CONTROLLERBUTTONDOWN; a.cbutton.button=BTN_CONFIRM; SDL_PushEvent(&a); } }
              break; } }
          continue;
        }
      }
      if(e.type!=SDL_CONTROLLERBUTTONDOWN) continue;
      switch(e.cbutton.button){
        case SDL_CONTROLLER_BUTTON_DPAD_UP:   nav(-1); break;
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN: nav(+1); break;
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  optAdjust(S.opts[sel],-1); break;
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: optAdjust(S.opts[sel], 1); break;
        case BTN_CONFIRM: {
          const Opt &o=S.opts[sel];
          if(o.type==OT_SUBMENU){ runSettings(o.sub,pad,ctx); beginScreenFx(); }
          else if(o.type==OT_TEXT){                            // A: edit via on-screen keyboard
            if(optEnabled(o)){
              if(!strcmp(o.key,"switch-touch-bindings"))editTouchPoints(ctx);
              else {
                char buf[128];
                if(promptText(o.label, iniGet(o.key,o.def), buf, sizeof(buf))) iniSet(o.key,buf);
              }
            }
            beginScreenFx();
          }
          else if(o.type==OT_MULTI){ if(optEnabled(o)) moduleListPicker(o); beginScreenFx(); }
          else if(o.type==OT_CHOICE && o.nch>2 && optEnabled(o)){ optChoosePopup(o,settingsDropdownAnchor(settingsRowY(S,top,sel),settingsRowH(),
                [&] { renderSettings(S,sel,top,ctx); })); } // dropdown for >2 choices
          else optAdjust(o,1);                                 // toggle for 2-choice / range
          break;
        }
        case BTN_SETTINGS:
          showOptionHelp(S.title,S.opts[sel],ctx&&*ctx?"Per-game override":"Global Vita3K setting");
          beginScreenFx();
          break;
        case SDL_CONTROLLER_BUTTON_X:
          if(resetOption(S.opts[sel])) toastStatic(
            g_active==&g_game?"Setting reset to global":"Setting reset to default");
          break;
        case BTN_CANCEL: return;
      }
      top=settingsTopForSelection(S,sel,top);
      savedSelection=sel; savedTop=top;   // remember position for next entry
    }
    refreshOptions();
    renderSettings(S,sel,top,ctx);
    presentUi();
    waitForNextFrame();
  }
}
// The settings root separates launcher/library tools from Vita3K emulator
// settings. Content selected in the full file manager is staged here before
// Vita3K.nro --install is chainloaded.
static bool g_rescanAfterSettings = false;    // reserved: main() re-scans on return
static bool g_pendingInstall = false;         // set by the firmware/install flows → main() chainloads Vita3K --install

// ---------------------------------------------------------------------------
// Vita install staging shared by the full file manager's contextual PKG,
// license, and firmware actions. Remote files are copied into install/ before
// the emulator starts, so no devoptab or network mount survives the chainload.
// ---------------------------------------------------------------------------
struct BrowseEntry { std::string name; bool isDir; bool isUp; long long size; };
enum class ImportKind { PackageLicense, FirmwarePup };
enum class ImportFileType { Package, License, Firmware, Archive };
struct ImportSelection { std::string path,name,directory; long long size=0; ImportFileType type=ImportFileType::Package; };
struct ImportStageFile { std::string source,name; long long size=0; ImportFileType type=ImportFileType::Package; };

static std::string lowerAscii(std::string text){
  for(char &character:text) character=(char)tolower((unsigned char)character);
  return text;
}
static std::string fileExtensionLower(const std::string &name){
  const size_t dot=name.find_last_of('.');
  return dot==std::string::npos?std::string():lowerAscii(name.substr(dot));
}
static bool importFileType(const std::string &name,ImportKind kind,ImportFileType *type){
  const std::string lower=lowerAscii(name),extension=fileExtensionLower(lower);
  if(kind==ImportKind::FirmwarePup){
    if(extension!=".pup") return false;
    if(type)*type=ImportFileType::Firmware;
    return true;
  }
  if(extension==".pkg"){
    if(type)*type=ImportFileType::Package;
    return true;
  }
  if(lower=="work.bin"||extension==".rif"||extension==".bin"){
    if(type)*type=ImportFileType::License;
    return true;
  }
  // Game archives are handled by the emulator installer.
  if(extension==".vpk"||extension==".zip"||extension==".7z"||extension==".vci"){
    if(type)*type=ImportFileType::Archive;
    return true;
  }
  return false;
}
static bool safeImportName(const std::string &name){
  if(name.empty()||name=="."||name==".."||name.size()>NAME_MAX||
     name.find('/')!=std::string::npos||name.find('\\')!=std::string::npos) return false;
  for(unsigned char character:name) if(character<0x20||character==0x7f) return false;
  return true;
}

// join a directory and a child name into an absolute sdmc path (root already ends in '/').
static std::string browseChild(const std::string &dir, const std::string &name){
  if(!dir.empty() && dir.back()=='/') return dir + name;
  return dir + "/" + name;
}
static std::string normalizedBrowseRoot(std::string root){
  while(root.size()>1&&root.back()=='/') root.pop_back();
  return root;
}
static bool browseIsRoot(const std::string &dir,const std::string &root){
  return normalizedBrowseRoot(dir)==normalizedBrowseRoot(root);
}
// One level up, constrained to the selected SD/USB/SMB browse root.
static std::string browseParent(const std::string &dir,const std::string &root){
  std::string d = dir;
  while(d.size()>1 && d.back()=='/') d.pop_back();
  const std::string boundary=normalizedBrowseRoot(root);
  if(d==boundary||d.size()<=boundary.size()) return root;
  size_t slash = d.find_last_of('/');
  if(slash==std::string::npos) return root;
  std::string p = d.substr(0, slash);
  if(p.size()<boundary.size()||p.compare(0,boundary.size(),boundary)!=0) return root;
  return p.empty()?root:p;
}
static std::string browseFmtSize(long long bytes){
  char b[32]; double mb=(double)bytes/(1024.0*1024.0);
  if(mb>=1024.0) snprintf(b,sizeof(b),"%.2f GB", mb/1024.0);
  else           snprintf(b,sizeof(b),"%.0f MB", mb);
  return b;
}
// List supported files only, with folders first and a root-constrained parent row.
static bool browseList(const std::string &dir,const std::string &root,ImportKind kind,
                       std::vector<BrowseEntry> &out,std::string *error=nullptr){
  out.clear();
  if(error)error->clear();
  if(!browseIsRoot(dir,root)) out.push_back({ "..", true, true, 0 });
  std::vector<BrowseEntry> dirs, files;
  DIR *directory=opendir(dir.c_str());
  if(!directory){if(error)*error="Could not open this storage folder.";return false;}
  struct dirent *entry;
  while((entry=readdir(directory))){
    if(entry->d_name[0]=='.') continue;
    std::string name=entry->d_name;
    if(!safeImportName(name))continue;
    struct stat fileStat{};
    if(stat(browseChild(dir,name).c_str(),&fileStat)!=0)continue;
    if(S_ISDIR(fileStat.st_mode))dirs.push_back({name,true,false,0});
    else if(S_ISREG(fileStat.st_mode)&&importFileType(name,kind,nullptr))
      files.push_back({name,false,false,(long long)fileStat.st_size});
  }
  closedir(directory);
  auto byName=[](const BrowseEntry&a,const BrowseEntry&b){ return strcasecmp(a.name.c_str(),b.name.c_str())<0; };
  std::sort(dirs.begin(),dirs.end(),byName);
  std::sort(files.begin(),files.end(),byName);
  for(auto &x:dirs)  out.push_back(x);
  for(auto &x:files) out.push_back(x);
  return true;
}

static std::string g_smbMountSignature;
static bool runCancellableStorageTask(const char *title,const std::string &detail,
    const std::function<bool(const std::atomic_bool&,std::string&)> &task,std::string &error){
  std::atomic_bool cancel{false},complete{false};bool ok=false;std::string workerError;
  std::thread worker([&]{ok=task(cancel,workerError);complete.store(true,std::memory_order_release);
    SDL_Event wake{};wake.type=USB_STATUS_EVENT;SDL_PushEvent(&wake);});
  beginScreenFx();
  while(!complete.load(std::memory_order_acquire)){
    if(!beginUiFrame()){cancel.store(true,std::memory_order_release);break;}
    SDL_Event event;while(pollUiEvent(event)){pumpStick(event);int x=0,y=0;const TouchKind touch=touchFeed(event,&x,&y);
      if((event.type==SDL_CONTROLLERBUTTONDOWN&&event.cbutton.button==BTN_CANCEL)||
         (touch==TOUCH_TAP&&y>=SH-80))cancel.store(true,std::memory_order_release);}
    clearUiBackground();drawLocalizedHeader(title,nullptr);
    drawTextC(g_font,SW/2,SH/2-18,fittedText(g_font,detail,SW-140).c_str(),COL_TXT);
    if(cancel.load(std::memory_order_acquire))drawTextC(g_font_sm,SW/2,SH/2+30,"Cancelling...",COL_DIM);
    else {FootItem footer[]={{"B","Cancel"}};drawFooterHints(footer,1,SH-26);}
    drawFadeIn();presentUi();waitForNextFrame();
  }
  cancel.store(true,std::memory_order_release);if(worker.joinable())worker.join();
  error=std::move(workerError);return ok;
}

static bool mountSmbWithUi(const Vita3KLauncher::Storage::SmbShare &share,
                           bool reconnect,std::string &error){
  const std::string detail=(reconnect?"Reconnecting to ":"Connecting to ")+
    (share.name.empty()?share.server:share.name);
  return runCancellableStorageTask(reconnect?"Reconnect SMB share":"Connect SMB share",detail,
    [&](const std::atomic_bool &cancel,std::string &failure){
      return reconnect?Vita3KLauncher::Storage::ReconnectSmb(share.id,&failure,&cancel):
        Vita3KLauncher::Storage::MountSmb(share,&failure,&cancel);},error);
}

static bool appendConfiguredSmb(std::vector<Vita3KLauncher::Storage::Location> &locations,
                                std::string &error){
  using namespace Vita3KLauncher::Storage;
  error.clear();
  const bool enabled=strcmp(storeGet(g_global,"Wrapper/SmbEnabled","false"),"false")!=0;
  if(!enabled){
    if(IsSmbMounted("main")) UnmountSmb("main",nullptr);
    g_smbMountSignature.clear();
    return false;
  }
  if(!g_networkReady){error="SMB is unavailable because network initialization failed.";return false;}
  SmbShare share;
  share.id="main";
  share.name="SMB";
  share.server=trim(storeGet(g_global,"Wrapper/SmbServer",""));
  share.share=trim(storeGet(g_global,"Wrapper/SmbShare",""));
  share.path=trim(storeGet(g_global,"Wrapper/SmbPath",""));
  share.user=trim(storeGet(g_global,"Wrapper/SmbUser",""));
  share.password=storeGet(g_global,"Wrapper/SmbPassword","");
  share.domain=trim(storeGet(g_global,"Wrapper/SmbDomain",""));
  if(share.server.empty()||share.share.empty()){
    error="Configure both SMB server and share in Launcher settings.";
    return false;
  }
  const std::string signature=share.server+'\n'+share.share+'\n'+share.path+'\n'+share.user+'\n'+share.password+'\n'+share.domain;
  if(signature!=g_smbMountSignature){
    if(!UnmountSmb("main",&error))return false;
    g_smbMountSignature.clear();
  }
  if(!IsSmbMounted("main")){
    if(!mountSmbWithUi(share,false,error))return false;
    g_smbMountSignature=signature;
  }
  std::string path=SmbBrowsePath(share);
  if(path.empty()){error="The configured SMB start folder is invalid.";return false;}
  Vita3KLauncher::Storage::Location location;
  location.path=path;location.label="SMB - "+share.server+"/"+share.share;
  location.id="smb:"+share.id;location.mount_alias=Vita3KLauncher::Storage::SmbRootPath(share.id);
  locations.push_back(std::move(location));
  return true;
}

static std::vector<Vita3KLauncher::Storage::Location> importLocations(std::string &warning){
  std::vector<Vita3KLauncher::Storage::Location> locations=Vita3KLauncher::Storage::ListLocalLocations();
  std::string smbWarning;
  appendConfiguredSmb(locations,smbWarning);
  warning.clear();
#ifndef __SWITCH2__
  if(!g_usbReady.load(std::memory_order_acquire)){
    if(!g_storageWorkerComplete.load(std::memory_order_acquire))warning="USB storage is still being initialized";
    else if(!g_usbError.empty())warning=g_usbError;
  }
#endif
  if(!smbWarning.empty()){
    if(!warning.empty())warning+="  ";
    warning+=smbWarning;
  }
  return locations;
}

static bool chooseImportLocation(Vita3KLauncher::Storage::Location &selected){
  using Vita3KLauncher::Storage::Location;
  std::string warning;
  std::vector<Location> locations=importLocations(warning);
  std::uint64_t generation=Vita3KLauncher::Storage::UsbStatusGeneration();
  int sel=0,top=0;
  beginScreenFx();
  for(;;){
    if(!beginUiFrame())return false;
    const std::uint64_t currentGeneration=Vita3KLauncher::Storage::UsbStatusGeneration();
    if(currentGeneration!=generation){
      std::string keep=locations.empty()?std::string():locations[std::min(sel,(int)locations.size()-1)].path;
      locations=importLocations(warning);generation=currentGeneration;sel=0;
      for(size_t index=0;index<locations.size();++index)if(locations[index].path==keep){sel=(int)index;break;}
      top=0;
    }
    const int rowH=ROW_H,listY=LIST_Y0;
    int visible=std::max(1,(SH-listY-settingsFooterReserve())/rowH);
    if(visible>(int)locations.size())visible=(int)locations.size();
    SDL_Event event;navRepeat();
    while(pollUiEvent(event)){
      pumpStick(event);
      int tx=0,ty=0;TouchKind touch=touchFeed(event,&tx,&ty);
      if(touchScrollList(touch,sel,top,(int)locations.size(),std::max(1,visible)))continue;
      if(touch==TOUCH_TAP){
        if(ty<topBarH()||ty>=SH-40)return false;
        for(int row=0;row<visible&&top+row<(int)locations.size();++row)
          if(ty>=listY+row*rowH&&ty<listY+(row+1)*rowH){sel=top+row;selected=locations[sel];return true;}
      }
      if(event.type!=SDL_CONTROLLERBUTTONDOWN)continue;
      const int count=(int)locations.size();
      if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_UP&&count)sel=(sel+count-1)%count;
      else if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_DOWN&&count)sel=(sel+1)%count;
      else if(event.cbutton.button==BTN_CONFIRM&&count){selected=locations[sel];return true;}
      else if(event.cbutton.button==BTN_CANCEL)return false;
      if(sel<top) top=sel;
      if(sel>=top+std::max(1,visible)) top=sel-std::max(1,visible)+1;
    }
    clearUiBackground();drawLocalizedHeader("Choose import storage",nullptr);
    int colX,colW,labelX,valX;listCol(&colX,&colW,&labelX,&valX);
    if(visible>0)glassPanel(colX-12,listY-10,colW+24,visible*rowH+18);
    for(int row=0;row<visible&&top+row<(int)locations.size();++row){
      int index=top+row,y=listY+row*rowH,current=index==sel;
      if(current){drawRowHighlight(colX,y,colW,rowH-2);}
      std::string label=fittedText(g_font,locations[index].label,colW-64);
      drawText(g_font,labelX,y+(rowH-fontHeight(g_font))/2,label.c_str(),current?COL_VAL:COL_TXT);
    }
    if(locations.empty())drawTextC(g_font,SW/2,SH/2,"No storage locations are available",COL_DIM);
    if(!warning.empty()){
      std::string shown=fittedText(g_font_sm,warning,SW-80);
      drawTextC(g_font_sm,SW/2,SH-76,shown.c_str(),(SDL_Color){240,160,95,255});
    }
    FootItem footer[]={{"A","Open"},{"B","Back"}};
    drawFooterHints(footer,2,SH-26);drawFadeIn();presentUi();waitForNextFrame();
  }
}

static bool validateImportFile(const std::string &path,ImportFileType type,long long expectedSize,
                               std::string &error){
  struct stat fileStat{};
  if(stat(path.c_str(),&fileStat)!=0||!S_ISREG(fileStat.st_mode)||fileStat.st_size<=0||
     (expectedSize>0&&fileStat.st_size!=expectedSize)){
    error="The selected source file is missing or changed while importing.";
    return false;
  }
  FILE *file=fopen(path.c_str(),"rb");
  if(!file){error="Could not open the selected source file.";return false;}
  unsigned char header[8]{};
  const size_t read=fread(header,1,sizeof(header),file);
  const bool readError=ferror(file)!=0;
  fclose(file);
  if(readError){error="Could not read the selected source file.";return false;}
  if(type==ImportFileType::Package){
    if(read<4||header[0]!=0x7f||header[1]!='P'||header[2]!='K'||header[3]!='G'){
      error="The selected file does not contain a valid Vita PKG header.";return false;
    }
  } else if(type==ImportFileType::License){
    if(fileStat.st_size!=512){error="A Vita work.bin/.rif license must be exactly 512 bytes.";return false;}
  } else if(type==ImportFileType::Archive){
    const bool zip=read>=4&&header[0]=='P'&&header[1]=='K'&&
                   (header[2]==0x03||header[2]==0x05||header[2]==0x07);
    const bool sevenZip=read>=6&&memcmp(header,"7z\xBC\xAF\x27\x1C",6)==0;
    const std::string extension=fileExtensionLower(path);
    if(extension!=".vci"&&!(extension==".7z"?sevenZip:zip)){
      error="The selected file is not a readable Vita archive.";return false;
    }
  } else if(read<5||memcmp(header,"SCEUF",5)!=0||fileStat.st_size<(1<<20)||
            fileStat.st_size>(512LL<<20)){
    error="The selected file does not contain a valid Vita firmware PUP header.";return false;
  }
  return true;
}

static bool recoverImportDestination(const std::string &destination,std::string &error){
  const std::string temporary=destination+".import.tmp";
  const std::string backup=destination+".import.old";
  bool currentExists=false,temporaryExists=false,backupExists=false;
  if(!queryRegularFile(destination,currentExists)||!queryRegularFile(temporary,temporaryExists)||
     !queryRegularFile(backup,backupExists)){
    error="An import destination is not a regular file.";return false;
  }
  bool changed=false;
  if(temporaryExists){if(remove(temporary.c_str())!=0){error="Could not remove an incomplete import.";return false;}changed=true;}
  if(!currentExists&&backupExists){
    if(rename(backup.c_str(),destination.c_str())!=0){error="Could not restore an interrupted import.";return false;}
    currentExists=true;backupExists=false;changed=true;
  }
  if(currentExists&&backupExists){
    if(remove(backup.c_str())!=0){error="Could not remove an old import backup.";return false;}
    changed=true;
  }
  if(changed&&R_FAILED(fsdevCommitDevice("sdmc"))){error="Could not commit import recovery to the SD card.";return false;}
  return true;
}

static bool recoverInterruptedImports(std::string &error){
  error.clear();
  DIR *directory=opendir(INSTALL_DIR);
  if(!directory){
    if(errno==ENOENT)return true;
    error="Could not scan the Vita3K install folder for interrupted imports.";
    return false;
  }
  std::vector<std::string> temporary,backups;
  struct dirent *entry;
  while((entry=readdir(directory))){
    const std::string name=entry->d_name;
    if(!safeImportName(name))continue;
    if(name.size()>11&&name.compare(name.size()-11,11,".import.tmp")==0)temporary.push_back(browseChild(INSTALL_DIR,name));
    else if(name.size()>11&&name.compare(name.size()-11,11,".import.old")==0)backups.push_back(browseChild(INSTALL_DIR,name));
  }
  closedir(directory);
  bool changed=false;
  for(const std::string &path:temporary){
    if(remove(path.c_str())!=0&&errno!=ENOENT){error="Could not remove an incomplete staged import.";return false;}
    changed=true;
  }
  for(const std::string &backup:backups){
    const std::string destination=backup.substr(0,backup.size()-11);
    bool currentExists=false;
    if(!queryRegularFile(destination,currentExists)){error="An interrupted import destination is invalid.";return false;}
    if(currentExists){
      if(remove(backup.c_str())!=0){error="Could not clean up an old import backup.";return false;}
    } else if(rename(backup.c_str(),destination.c_str())!=0){
      error="Could not restore a file from an interrupted import.";return false;
    }
    changed=true;
  }
  if(changed&&R_FAILED(fsdevCommitDevice("sdmc"))){error="Could not commit import recovery to the SD card.";return false;}
  return true;
}

struct ImportWorkerProgress {
  std::atomic_bool cancel{false};
  std::atomic<std::uint64_t> total{0},done{0};
  std::mutex mutex;
  std::string current;
};

static void setImportWorkerCurrent(ImportWorkerProgress &progress,const std::string &value){
  std::lock_guard<std::mutex> lock(progress.mutex);progress.current=value;
}

struct PreparedImport {
  ImportStageFile file;
  std::string destination,temporary,backup;
  bool skip=false,hadCurrent=false,activated=false;
};

static bool rollbackPreparedImports(std::vector<PreparedImport> &prepared,std::string &error){
  bool ok=true;
  for(auto iterator=prepared.rbegin();iterator!=prepared.rend();++iterator){
    PreparedImport &item=*iterator;
    bool destinationRemoved=true;
    if(item.activated&&remove(item.destination.c_str())!=0&&errno!=ENOENT){
      destinationRemoved=false;ok=false;
    }
    if(item.hadCurrent){
      if(destinationRemoved&&rename(item.backup.c_str(),item.destination.c_str())==0)
        item.hadCurrent=false;
      else
        ok=false;
    }
    if(remove(item.temporary.c_str())!=0&&errno!=ENOENT)ok=false;
  }
  if(R_FAILED(fsdevCommitDevice("sdmc")))ok=false;
  if(!ok){
    if(!error.empty())error+=' ';
    error+="Rollback was incomplete; preserved .import.old files will be recovered at the next launcher start.";
  }
  return ok;
}

static bool stageImportFilesWorker(const std::vector<ImportStageFile> &files,
                                   std::vector<std::string> &destinations,std::string &error,
                                   ImportWorkerProgress &progress){
  destinations.clear();error.clear();
  if(files.empty()){error="No files were selected for import.";return false;}
  if(mkdir(INSTALL_DIR,0777)!=0&&errno!=EEXIST){error="Could not create the Vita3K install folder.";return false;}
  std::vector<PreparedImport> prepared;
  prepared.reserve(files.size());
  std::uint64_t bytesToCopy=0;
  for(const ImportStageFile &file:files){
    if(!safeImportName(file.name)||file.size<=0){error="An imported filename or size is invalid.";return false;}
    const std::string lowerName=lowerAscii(file.name);
    for(const PreparedImport &existing:prepared)
      if(lowerAscii(existing.file.name)==lowerName){error="Two selected files use the same install filename.";return false;}
    if(!validateImportFile(file.source,file.type,file.size,error))return false;
    PreparedImport item;
    item.file=file;item.destination=browseChild(INSTALL_DIR,file.name);
    item.temporary=item.destination+".import.tmp";item.backup=item.destination+".import.old";
    if(!recoverImportDestination(item.destination,error))return false;
    item.skip=strcasecmp(item.file.source.c_str(),item.destination.c_str())==0;
    if(!item.skip)bytesToCopy+=(std::uint64_t)item.file.size;
    prepared.emplace_back(std::move(item));
  }
  struct statvfs space{};
  if(bytesToCopy&&statvfs(INSTALL_DIR,&space)==0){
    const unsigned __int128 available=(unsigned __int128)space.f_bavail*space.f_frsize;
    if(available<(unsigned __int128)bytesToCopy+8*1024*1024){error="There is not enough free SD-card space for this import.";return false;}
  }
  progress.total.store(bytesToCopy,std::memory_order_release);

  static std::array<unsigned char,256*1024> buffer{};
  std::uint64_t copiedTotal=0;
  for(PreparedImport &item:prepared){
    if(progress.cancel.load(std::memory_order_acquire)){
      error="Import cancelled.";rollbackPreparedImports(prepared,error);return false;
    }
    setImportWorkerCurrent(progress,item.file.name);
    if(item.skip){destinations.push_back(item.destination);continue;}
    remove(item.temporary.c_str());
    FILE *source=fopen(item.file.source.c_str(),"rb");
    FILE *destination=source?fopen(item.temporary.c_str(),"wb"):nullptr;
    struct stat openedSource{};
    if(!source||!destination||fstat(fileno(source),&openedSource)!=0||
       !S_ISREG(openedSource.st_mode)||openedSource.st_size!=item.file.size){
      if(source) fclose(source);
      if(destination) fclose(destination);
      remove(item.temporary.c_str());error="Could not open an import source or SD staging file.";
      rollbackPreparedImports(prepared,error);return false;
    }
    std::uint64_t copiedFile=0;
    bool ok=true,cancelled=false;
    while(copiedFile<(std::uint64_t)item.file.size){
      if(progress.cancel.load(std::memory_order_acquire)){cancelled=true;ok=false;break;}
      const size_t wanted=(size_t)std::min<std::uint64_t>(buffer.size(),(std::uint64_t)item.file.size-copiedFile);
      const size_t count=fread(buffer.data(),1,wanted,source);
      if(count==0||fwrite(buffer.data(),1,count,destination)!=count){ok=false;break;}
      copiedFile+=count;copiedTotal+=count;
      progress.done.store(copiedTotal,std::memory_order_release);
    }
    unsigned char extra=0;
    if(ok&&copiedFile==(std::uint64_t)item.file.size&&fread(&extra,1,1,source)!=0){
      ok=false;error="The selected source file changed while it was being imported.";
    }
    struct stat finishedSource{};
    if(ferror(source)||fstat(fileno(source),&finishedSource)!=0||
       !S_ISREG(finishedSource.st_mode)||finishedSource.st_size!=item.file.size){
      ok=false;
      if(error.empty())error="The selected source file changed while it was being imported.";
    }
    if(fclose(source)!=0)ok=false;
    if(fflush(destination)!=0||fsync(fileno(destination))!=0)ok=false;
    if(fclose(destination)!=0)ok=false;
    if(!ok||copiedFile!=(std::uint64_t)item.file.size||
       !validateImportFile(item.temporary,item.file.type,item.file.size,error)){
      remove(item.temporary.c_str());
      if(cancelled)error="Import cancelled.";else if(error.empty())error="The imported file could not be copied completely.";
      rollbackPreparedImports(prepared,error);return false;
    }
    destinations.push_back(item.destination);
  }

  for(PreparedImport &item:prepared){
    if(item.skip)continue;
    bool exists=false;
    if(!queryRegularFile(item.destination,exists)){
      error="An import destination changed unexpectedly.";
      rollbackPreparedImports(prepared,error);return false;
    }
    if(exists&&rename(item.destination.c_str(),item.backup.c_str())!=0){
      error="Could not preserve an existing staged file.";
      rollbackPreparedImports(prepared,error);return false;
    }
    item.hadCurrent=exists;
    if(rename(item.temporary.c_str(),item.destination.c_str())!=0){
      error="Could not activate an imported file.";
      rollbackPreparedImports(prepared,error);return false;
    }
    item.activated=true;
  }
  if(R_FAILED(fsdevCommitDevice("sdmc"))){
    error="Could not commit imported files to the SD card.";
    rollbackPreparedImports(prepared,error);return false;
  }
  for(PreparedImport &item:prepared){
    if(!item.skip&&!validateImportFile(item.destination,item.file.type,item.file.size,error)){
      rollbackPreparedImports(prepared,error);return false;
    }
  }
  bool cleanupOk=true;
  for(PreparedImport &item:prepared)if(item.hadCurrent&&remove(item.backup.c_str())!=0)cleanupOk=false;
  if(R_FAILED(fsdevCommitDevice("sdmc")))cleanupOk=false;
  if(!cleanupOk){error="Files were imported, but an old staging backup could not be removed safely.";return false;}
  return true;
}

static bool stageImportFiles(const std::vector<ImportStageFile> &files,
                             std::vector<std::string> &destinations,std::string &error){
  ImportWorkerProgress progress;std::atomic_bool complete{false};bool ok=false;
  appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad);
  std::thread worker([&]{ok=stageImportFilesWorker(files,destinations,error,progress);
    complete.store(true,std::memory_order_release);SDL_Event wake{};wake.type=USB_STATUS_EVENT;SDL_PushEvent(&wake);});
  while(!complete.load(std::memory_order_acquire)){
    if(!beginUiFrame()){progress.cancel.store(true,std::memory_order_release);break;}
    SDL_Event event;while(pollUiEvent(event)){pumpStick(event);
      if(event.type==SDL_CONTROLLERBUTTONDOWN&&event.cbutton.button==BTN_CANCEL)
        progress.cancel.store(true,std::memory_order_release);}
    const std::uint64_t total=progress.total.load(std::memory_order_acquire),done=progress.done.load(std::memory_order_acquire);
    std::string current;{std::lock_guard<std::mutex> lock(progress.mutex);current=progress.current;}
    const int percent=total?(int)((unsigned __int128)std::min(done,total)*100/total):0;
    const bool cancelling=progress.cancel.load(std::memory_order_acquire);
    const std::string status=cancelling?std::string(LauncherLocalization::Translate("Cancelling import..."))
      :std::string(LauncherLocalization::Translate(current.empty()?"Preparing import...":"Importing"));
    drawSetupProgress(percent,status.c_str(),cancelling?nullptr:current.c_str(),!cancelling);
    waitForNextFrame();
  }
  if(worker.joinable())
    worker.join();
  appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
  return ok;
}
// left-anchored name bounded to maxW: fits -> draw; overflow -> ellipsis.
static void drawEllipsisL(TTF_Font*f,int x,int y,int maxW,const char*s,SDL_Color c){
  if(maxW<=0||!s||!*s) return;
  if(textW(f,s)<=maxW){ drawText(f,x,y,s,c); return; }
  const std::string original=s;
  const std::string &shortened=ellipsizedText(f,original,maxW);
  drawText(f,x,y,shortened.c_str(),c);
}

static bool pathWithinBrowseRoot(const std::string &path,const std::string &root){
  const std::string normalizedPath=normalizedBrowseRoot(path),normalizedRoot=normalizedBrowseRoot(root);
  return normalizedPath==normalizedRoot||
    (normalizedPath.size()>normalizedRoot.size()&&normalizedPath.compare(0,normalizedRoot.size(),normalizedRoot)==0&&
     normalizedPath[normalizedRoot.size()]=='/');
}

static bool browseStorageFile(ImportKind kind,ImportSelection &selection){
  Vita3KLauncher::Storage::Location location;
  if(!chooseImportLocation(location))return false;
  const std::string root=location.path;
  std::string dir=storeGet(g_global,"Wrapper/LastImportDir",root.c_str());
  if(!pathWithinBrowseRoot(dir,root))dir=root;
  {DIR *directory=opendir(dir.c_str());if(directory)closedir(directory);else dir=root;}
  std::vector<BrowseEntry> entries;
  std::string listError;
  if(!browseList(dir,root,kind,entries,&listError)){
    modalMessage("Storage unavailable",{listError,location.label});return false;
  }
  int sel=0, top=0;

  // layout (fixed for the session; mirrors the settings list column + row height)
  const int bandH  = topBarH()-4;
  const int pathY  = bandH + 10;
  const int listY0 = pathY + fontHeight(g_font_sm) + 18;
  const int rowH   = ROW_H;
  const int hintY  = SH - 26;
  int vis = (SH - settingsFooterReserve() - listY0)/rowH; if(vis<1) vis=1;
  int colX,colW,labelX,valX; listCol(&colX,&colW,&labelX,&valX);
  const int fh = fontHeight(g_font), fhs = fontHeight(g_font_sm);

  auto enterDir=[&](const std::string &next)->bool{
    std::vector<BrowseEntry> updated;std::string failure;
    if(!pathWithinBrowseRoot(next,root)||!browseList(next,root,kind,updated,&failure)){
      modalMessage("Could not open folder",{failure.empty()?uiText("The selected folder is outside this storage root."):failure});
      beginScreenFx();return false;
    }
    dir=next;entries.swap(updated);sel=0;top=0;g_hy=-1;return true;
  };
  std::uint64_t usbGeneration=Vita3KLauncher::Storage::UsbStatusGeneration();
  beginScreenFx();
  for(;;){
    if (!beginUiFrame()) return false;
    const std::uint64_t currentGeneration=Vita3KLauncher::Storage::UsbStatusGeneration();
    if(currentGeneration!=usbGeneration){
      usbGeneration=currentGeneration;
      if(root.rfind("ums",0)==0){
        bool found=false;
        for(const auto &usb:Vita3KLauncher::Storage::ListUsbLocations())if(normalizedBrowseRoot(usb.path)==normalizedBrowseRoot(root)){found=true;break;}
        if(!found){modalMessageStatic("USB storage removed",{"The selected USB device was disconnected.","No partial import file was kept."});return false;}
      }
    }
    SDL_Event e;
    navRepeat();
    while(pollUiEvent(e)){
      pumpStick(e);
      { int tx=0,ty=0; TouchKind tk=touchFeed(e,&tx,&ty);              // touchscreen
        if(touchScrollList(tk,sel,top,(int)entries.size(),vis)) continue;
        if(tk==TOUCH_TAP){
          if(ty<bandH){ return false; }
          if(ty>=SH-40){ if(browseIsRoot(dir,root)) return false; enterDir(browseParent(dir,root)); continue; }
          for(int r=0;r<vis && top+r<(int)entries.size();r++){ int y=listY0+r*rowH;
            if(ty>=y && ty<y+rowH){ sel=top+r;
              SDL_Event a; memset(&a,0,sizeof(a)); a.type=SDL_CONTROLLERBUTTONDOWN; a.cbutton.button=BTN_CONFIRM; SDL_PushEvent(&a); break; } }
          continue;
        }
      }
      if(e.type!=SDL_CONTROLLERBUTTONDOWN) continue;
      int n=(int)entries.size();
      switch(e.cbutton.button){
        case SDL_CONTROLLER_BUTTON_DPAD_UP:   if(n) sel=(sel+n-1)%n; break;
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN: if(n) sel=(sel+1)%n;   break;
        case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:  sel-=vis; if(sel<0) sel=0; break;      // page jump
        case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: sel+=vis; if(sel>=n) sel=n?n-1:0; break;
        case BTN_CONFIRM: {
          if(!n) break;
          BrowseEntry &en = entries[sel];
          if(en.isUp)        enterDir(browseParent(dir,root));
          else if(en.isDir)  enterDir(browseChild(dir,en.name));
          else {
            ImportFileType type;
            if(!importFileType(en.name,kind,&type))break;
            selection={browseChild(dir,en.name),en.name,dir,en.size,type};
            storeSet(g_global,"Wrapper/LastImportDir",dir.c_str());
            storeSave(g_global,LAUNCHER_INI);
            return true;
          }
          break;
        }
        case BTN_CANCEL:
          if(browseIsRoot(dir,root)) return false;
          enterDir(browseParent(dir,root));
          break;
      }
      if(sel<top) top=sel;
      if(sel>=top+vis) top=sel-vis+1;
      if(top<0) top=0;
    }

    // render ------------------------------------------------------------------
    clearUiBackground();
    drawLocalizedHeader(kind==ImportKind::FirmwarePup?"Import Vita firmware PUP":"Import Vita package / license", location.label.c_str());
    int n=(int)entries.size();
    drawScrollTextL(g_font, labelX, pathY, valX-labelX, dir.c_str(), COL_HI);   // current path
    glassPanel(colX-12,listY0-10,colW+24,vis*rowH+18);
    if(n){                                        // eased highlight bar + left accent (matches settings)
      float ty=(float)(listY0+(sel-top)*rowH+1);
      g_hy=(!g_uiAnimations||g_hy<0)?ty:g_hy+(ty-g_hy)*0.30f;
      drawRowHighlight(colX,(int)g_hy,colW,rowH-2);
    }
    for(int r=0;r<vis && top+r<n;r++){
      int i=top+r, y=listY0+r*rowH+(rowH-fh)/2, ys=listY0+r*rowH+(rowH-fhs)/2; bool cur=(i==sel);
      BrowseEntry &en=entries[i];
      SDL_Color nc = cur?COL_VAL:(en.isDir?COL_HI:COL_TXT);            // folders drawn in the accent colour
      if(en.isUp){ drawText(g_font,labelX,y,".. (up one level)",nc); continue; }
      if(en.isDir){
        std::string nm = en.name + "/";
        if(cur) drawScrollTextL(g_font,labelX,y,valX-labelX-96,nm.c_str(),nc);
        else    drawEllipsisL  (g_font,labelX,y,valX-labelX-96,nm.c_str(),nc);
        drawTextR(g_font_sm,valX,ys,"folder",cur?COL_VAL:COL_DIM);
      } else {
        if(cur) drawScrollTextL(g_font,labelX,y,valX-labelX-150,en.name.c_str(),nc);
        else    drawEllipsisL  (g_font,labelX,y,valX-labelX-150,en.name.c_str(),nc);
        std::string sz=browseFmtSize(en.size);
        drawTextR(g_font_sm,valX,ys,sz.c_str(),cur?COL_VAL:COL_DIM);
      }
    }
    if(n==0) drawTextC(g_font,SW/2,listY0+rowH,
      kind==ImportKind::FirmwarePup?"No folders or .pup files here":"No Vita .pkg, .vpk, .zip, .7z, .vci or license files here",COL_DIM);
    if(n>vis){                                    // slim scrollbar (matches settings)
      int trH=vis*rowH, trX=colX+colW+16, trY=listY0-2;
      fillRect(trX,trY,4,trH,(SDL_Color){40,44,54,255});
      int thH=trH*vis/n, denom=(n-vis>0?n-vis:1);
      fillRect(trX,trY+(trH-thH)*top/denom,4,thH,COL_SEL);
    }
    FootItem footer[]={{"A","Open / Select"},{"B","Up / Back"}};
    drawFooterHints(footer,2,hintY);
    drawFadeIn();
    presentUi();
    waitForNextFrame();
  }
}

static bool findCompanionLicense(const ImportSelection &package,ImportStageFile &license){
  DIR *directory=opendir(package.directory.c_str());
  if(!directory)return false;
  std::vector<ImportStageFile> candidates;
  const std::string packageStem=lowerAscii(package.name.substr(0,package.name.size()-fileExtensionLower(package.name).size()));
  struct dirent *entry;
  while((entry=readdir(directory))){
    const std::string name=entry->d_name;
    ImportFileType type;
    if(!safeImportName(name)||!importFileType(name,ImportKind::PackageLicense,&type)||type!=ImportFileType::License)continue;
    const std::string path=browseChild(package.directory,name);
    struct stat fileStat{};
    if(stat(path.c_str(),&fileStat)!=0||!S_ISREG(fileStat.st_mode)||fileStat.st_size!=512)continue;
    candidates.push_back({path,name,(long long)fileStat.st_size,type});
  }
  closedir(directory);
  if(candidates.empty())return false;
  auto priority=[&](const ImportStageFile &candidate){
    const std::string lower=lowerAscii(candidate.name);
    if(lower=="work.bin")return 0;
    const std::string extension=fileExtensionLower(lower);
    const std::string stem=lower.substr(0,lower.size()-extension.size());
    return stem==packageStem?1:2;
  };
  std::stable_sort(candidates.begin(),candidates.end(),[&](const ImportStageFile &left,const ImportStageFile &right){return priority(left)<priority(right);});
  if(priority(candidates.front())==2&&candidates.size()!=1)return false;
  license=candidates.front();
  return true;
}

// Stage a Vita PKG or license selected by either the legacy picker or the full
// file manager, then hand off to the emulator installer. A package automatically
// offers the best adjacent 512-byte work.bin/.rif companion in the same folder.
// A retail PKG needs a license. When no work.bin sits next to it, offer to type
// the zRIF key instead; install_pkg turns that into the license itself. Returns
// false only when the user backs out of installing altogether.
static bool offerZrifForPackage(bool &staged){
  staged=false;
  static const char *choices[]={"Enter the zRIF license key","Install without a license","Cancel"};
  const int choice=choicePanel("No license found for this package",choices,3);
  if(choice<0||choice==2)return false;
  if(choice==1)return true;
  std::vector<char> typed(2048);
  if(!promptTextAdvanced("zRIF license key","",typed.data(),typed.size(),false,false))return false;
  const std::string key=trim(typed.data());
  if(key.empty()){
    modalMessageStatic("No key entered",{"Nothing was entered, so the package was not staged."});
    return false;
  }
  if(!writeAtomicText(INSTALL_ZRIF,key+"\n")){
    modalMessageStatic("Could not stage the key",{"The zRIF could not be written to the SD card."});
    return false;
  }
  staged=true;
  return true;
}

// A package or archive already on the SD card is read where it lies, instead of
// being copied into install/ only to be extracted a moment later - that copy is
// the slow first progress bar, and for a multi-gigabyte title it is most of the
// wait. The installer looks for a package's license in the target's own folder,
// so a companion work.bin is still found. USB and SMB sources must still be
// staged: those devices are not mounted in the emulator process.
static bool stagePackageOrLicense(const ImportSelection &selected){
  const bool installInPlace=(selected.type==ImportFileType::Archive
                             ||selected.type==ImportFileType::Package)
    && selected.path.rfind("sdmc:/",0)==0;
  std::vector<ImportStageFile> files={{selected.path,selected.name,selected.size,selected.type}};
  bool zrifStaged=false;
  if(selected.type==ImportFileType::Package){
    ImportStageFile companion;
    const bool hasCompanion=findCompanionLicense(selected,companion);
    if(hasCompanion&&!installInPlace){
      if(confirmBox("Companion license found",{companion.name,"",uiText("Import the companion license with the selected package?")}))files.push_back(companion);
    } else if(!hasCompanion&&!offerZrifForPackage(zrifStaged))return false;
  } else if(selected.type==ImportFileType::Archive){
    // A game archive from a download site is usually a .pkg in a zip, which needs
    // a license just like a bare .pkg. Reading the zip's index is quick even for a
    // multi-gigabyte file, so ask now rather than after a long unpack.
    const ArchiveContents contents=fileExtensionLower(selected.path)==".7z"?ArchiveContents{}:archive_inspect(selected.path);
    if(contents.readable&&contents.package&&!contents.license&&!contents.app_content){
      ImportStageFile companion;
      if(!findCompanionLicense(selected,companion)&&!offerZrifForPackage(zrifStaged))return false;
    }
  }
  // A key left over from an earlier attempt must never be applied to this one.
  if(!zrifStaged&&remove(INSTALL_ZRIF)!=0&&errno!=ENOENT){
    modalMessageStatic("Import failed",{"A stale zRIF request could not be removed."});return false;
  }
  std::vector<std::string> destinations;std::string error;
  if(installInPlace){
    if(!validateImportFile(selected.path,selected.type,selected.size,error)){
      modalMessage("Import failed",{error});beginScreenFx();return false;
    }
  } else if(!stageImportFiles(files,destinations,error)){
    modalMessage(error=="Import cancelled."?"Import cancelled":"Import failed",{error});beginScreenFx();return false;
  }
  if(selected.type==ImportFileType::Package||selected.type==ImportFileType::Archive){
    const std::string packagePath=installInPlace?selected.path:browseChild(INSTALL_DIR,selected.name);
    if(!writeAtomicText(INSTALL_TARGET,packagePath+"\n")){
      modalMessageStatic("Import staged",{"The files were copied safely, but the one-shot installer request could not be written.",
        "They remain in sdmc:/switch/vita3k/install/ for a later retry."});return false;
    }
  } else {
    if(remove(INSTALL_TARGET)!=0&&errno!=ENOENT){
      modalMessageStatic("Import staged",{"The license was copied safely, but a stale installer request could not be removed.",
        "Restart the launcher before installing."});return false;
    }
    (void)fsdevCommitDevice("sdmc");
  }
  toastStatic(installInPlace?"Starting Vita3K installer"
    :selected.type==ImportFileType::Package?"Package staged - starting Vita3K installer"
    :selected.type==ImportFileType::Archive?"Archive staged - starting Vita3K installer"
    :"License staged - starting Vita3K installer");
  g_pendingInstall=true;return true;
}

static bool stageFirmwarePup(const ImportSelection &selected){
  static const char *roles[]={"Pre-install firmware","System firmware","System data / font"};
  const int role=choicePanel("Choose PUP role",roles,3);
  if(role<0||role>=3)return false;
  std::vector<ImportStageFile> files={{selected.path,FIRMWARE_PUP_NAMES[role],selected.size,ImportFileType::Firmware}};
  std::vector<std::string> destinations;std::string error;
  if(!stageImportFiles(files,destinations,error)){
    modalMessage(error=="Import cancelled."?"Import cancelled":"Firmware import failed",{error});beginScreenFx();return false;
  }
  if(remove(INSTALL_TARGET)!=0&&errno!=ENOENT){
    modalMessageStatic("Firmware staged",{"The PUP was copied safely, but a stale installer request could not be removed."});return false;
  }
  (void)fsdevCommitDevice("sdmc");
  std::vector<std::string> missing;
  if(firmware_local_files_present(&missing)){
    if(confirmBoxStatic("Firmware files ready",{"All three Vita firmware PUPs are staged.","","Start the Vita3K installer now?"})){
      g_pendingInstall=true;return true;
    }
  } else {
    std::vector<std::string> lines={"Imported as "+std::string(FIRMWARE_PUP_NAMES[role])+".","","Still needed:"};
    for(const std::string &name:missing)lines.push_back("   "+name);
    modalMessage("Firmware PUP imported",lines);
  }
  beginScreenFx();return false;
}

// Legacy wrappers retained for the graphical firmware setup flow. Normal Vita
// content installation is exposed from the full file manager below.
[[maybe_unused]] static bool browseInstallPkg(){
  ImportSelection selected;
  return browseStorageFile(ImportKind::PackageLicense,selected)&&stagePackageOrLicense(selected);
}

[[maybe_unused]] static bool importFirmwarePup(){
  ImportSelection selected;
  return browseStorageFile(ImportKind::FirmwarePup,selected)&&stageFirmwarePup(selected);
}

// ---------------------------------------------------------------------------
// Full storage browser / file manager. Vita package, license, and firmware
// installation is exposed as a contextual file action instead of a separate
// filtered import browser.
// ---------------------------------------------------------------------------
static std::string joinPath(const std::string &base,const std::string &name){
  std::string result=base;
  if(!result.empty()&&result.back()=='/')result.pop_back();
  return result+"/"+name;
}

static std::string foldedKey(std::string value){
  std::transform(value.begin(),value.end(),value.begin(),[](unsigned char c){return (char)tolower(c);});
  return value;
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
  g_storageWorkerComplete.store(true,std::memory_order_release);
}

static void startStorageWorker(){
  stopStorageWorker();
  g_storageWorkerCancel.store(false,std::memory_order_release);
  g_storageWorkerComplete.store(false,std::memory_order_release);
  const auto shares=loadSmbSharesFromStore();
  const bool networkReady=g_networkReady;
  g_storageWorker=std::thread([shares,networkReady]{
#ifdef __SWITCH2__
    // (no USB host on the Switch 2: kaiHEN never answers usb:hs)
    g_usbError.clear();
    g_usbReady.store(false,std::memory_order_release);
#else
    std::string usbError;
    const bool usbReady=Vita3KLauncher::Storage::InitializeUsb(&usbError);
    g_usbError=std::move(usbError);
    g_usbReady.store(usbReady,std::memory_order_release);
#endif
    if(networkReady)for(const auto &share:shares){
      if(g_storageWorkerCancel.load(std::memory_order_acquire))break;
      if(!share.auto_mount)continue;
      std::string error;
      Vita3KLauncher::Storage::MountSmb(share,&error,&g_storageWorkerCancel);
    }
    g_storageWorkerComplete.store(true,std::memory_order_release);
    SDL_Event event{};event.type=USB_STATUS_EVENT;SDL_PushEvent(&event);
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

static bool removeTreeInternal(const std::string &path){
  if(filesystemRoot(path))return false;
  struct stat info{};
  if(lstat(path.c_str(),&info)!=0)return errno==ENOENT;
  if(S_ISREG(info.st_mode)||S_ISLNK(info.st_mode))return remove(path.c_str())==0;
  if(!S_ISDIR(info.st_mode))return false;
  DIR *directory=opendir(path.c_str());if(!directory)return false;
  bool ok=true;struct dirent *entry;
  while(ok&&(entry=readdir(directory))){
    if(!strcmp(entry->d_name,".")||!strcmp(entry->d_name,".."))continue;
    ok=removeTreeInternal(joinPath(path,entry->d_name));
  }
  if(closedir(directory)!=0)ok=false;
  return ok&&rmdir(path.c_str())==0;
}

struct TransferState{
  std::atomic<std::uint64_t> total{0},done{0};
  std::string current,error;
  std::vector<unsigned char> buffer=std::vector<unsigned char>(1<<18);
  std::mutex details;
  std::atomic<bool> cancelled{false};
};

static void setTransferDetail(TransferState &state,const std::string &current,const std::string &error={}){
  std::lock_guard<std::mutex> lock(state.details);
  if(!current.empty())state.current=current;
  if(!error.empty())state.error=error;
}

static std::string transferError(TransferState &state){
  std::lock_guard<std::mutex> lock(state.details);return state.error;
}

static bool transferFrame(TransferState &state){
  if(!beginUiFrame()){state.cancelled.store(true);return false;}
  SDL_Event event;
  while(pollUiEvent(event)){
    pumpStick(event);int tx=0,ty=0;
    if(touchFeed(event,&tx,&ty)==TOUCH_TAP&&ty>=SH-80)state.cancelled.store(true);
    if(event.type==SDL_CONTROLLERBUTTONDOWN&&event.cbutton.button==BTN_CANCEL)state.cancelled.store(true);
  }
  std::string current;{std::lock_guard<std::mutex> lock(state.details);current=state.current;}
  clearUiBackground();drawLocalizedHeader("File transfer",nullptr);
  const int width=SW*2/3,x=(SW-width)/2,y=SH/2-24,height=42;
  glassPanel(x-32,settingsListY(),width+64,y+132-settingsListY());
  drawTextC(g_font_sm,SW/2,settingsListY()+28,
            ellipsizedText(g_font_sm,current,width).c_str(),COL_DIM);
  const std::uint64_t done=state.done.load(),total=state.total.load();
  const std::uint64_t progress=total?std::min(done,total):0;
  drawProgressBar(x,y,width,height,total?(double)progress/total:0.0);
  char status[96];
  snprintf(status,sizeof(status),"%d%%  -  %.1f / %.1f MiB",
           total?(int)(progress*100/total):0,done/1048576.0,total/1048576.0);
  drawTextC(g_font,SW/2,y+66,status,COL_TXT);
  if(state.cancelled.load())drawTextC(g_font_sm,SW/2,SH-48,"Cancelling...",COL_VAL);
  else {FootItem footer[]={{"B","Cancel"}};drawFooterHints(footer,1,SH-26);}
  presentUi();return !state.cancelled.load();
}

static bool measureTree(const std::string &path,TransferState &state){
  if(state.cancelled.load())return false;
  struct stat info{};
  if(lstat(path.c_str(),&info)!=0){setTransferDetail(state,{},"Source is no longer available");return false;}
  if(S_ISREG(info.st_mode)){state.total.fetch_add((std::uint64_t)info.st_size);return true;}
  if(!S_ISDIR(info.st_mode)){setTransferDetail(state,{},"Unsupported file type");return false;}
  DIR *directory=opendir(path.c_str());
  if(!directory){setTransferDetail(state,{},"Could not open a source folder");return false;}
  bool ok=true;struct dirent *entry;
  while(ok&&!state.cancelled.load()&&(entry=readdir(directory))){
    if(!strcmp(entry->d_name,".")||!strcmp(entry->d_name,".."))continue;
    ok=measureTree(joinPath(path,entry->d_name),state);
  }
  if(closedir(directory)!=0)ok=false;
  return ok;
}

static bool copyFileAtomic(const std::string &source,const std::string &destination,TransferState &state){
  setTransferDetail(state,fileNameOf(source));
  const std::string partial=destination+".nx-part",backup=destination+".nx-old";
  remove(partial.c_str());
  FILE *input=fopen(source.c_str(),"rb");
  if(!input){setTransferDetail(state,{},"Could not open the source file");return false;}
  FILE *output=fopen(partial.c_str(),"wb");
  if(!output){fclose(input);setTransferDetail(state,{},"Could not create the destination file");return false;}
  bool ok=true;
  while(ok&&!state.cancelled.load()){
    const size_t count=fread(state.buffer.data(),1,state.buffer.size(),input);
    if(count){
      if(fwrite(state.buffer.data(),1,count,output)!=count){setTransferDetail(state,{},"Write failed; check free space and permissions");ok=false;break;}
      state.done.fetch_add(count);
    }
    if(count<state.buffer.size()){if(ferror(input)){setTransferDetail(state,{},"Read failed");ok=false;}break;}
  }
  if(state.cancelled.load())ok=false;
  if(ok&&fflush(output)!=0){setTransferDetail(state,{},"Could not flush the destination file");ok=false;}
  if(ok&&fsync(fileno(output))!=0){setTransferDetail(state,{},"Could not commit the destination file");ok=false;}
  if(fclose(input)!=0&&ok){setTransferDetail(state,{},"Could not close the source file");ok=false;}
  if(fclose(output)!=0&&ok){setTransferDetail(state,{},"Could not close the destination file");ok=false;}
  if(!ok){remove(partial.c_str());return false;}
  struct stat destinationInfo{};const bool existed=lstat(destination.c_str(),&destinationInfo)==0;
  if(existed){
    struct stat oldInfo{};
    if(lstat(backup.c_str(),&oldInfo)==0||rename(destination.c_str(),backup.c_str())!=0){
      setTransferDetail(state,{},"Could not preserve the existing destination");remove(partial.c_str());return false;
    }
  }
  if(rename(partial.c_str(),destination.c_str())!=0){
    if(existed)rename(backup.c_str(),destination.c_str());
    setTransferDetail(state,{},"Could not finalize the copied file");remove(partial.c_str());return false;
  }
  if(existed)remove(backup.c_str());
  return true;
}

static bool copyTree(const std::string &source,const std::string &destination,TransferState &state){
  struct stat info{};
  if(lstat(source.c_str(),&info)!=0){setTransferDetail(state,{},"Source is no longer available");return false;}
  if(S_ISREG(info.st_mode))return copyFileAtomic(source,destination,state);
  if(!S_ISDIR(info.st_mode)){setTransferDetail(state,{},"Unsupported file type");return false;}
  if(mkdir(destination.c_str(),0777)!=0){setTransferDetail(state,{},"Could not create a destination folder");return false;}
  DIR *directory=opendir(source.c_str());
  if(!directory){setTransferDetail(state,{},"Could not open a source folder");return false;}
  bool ok=true;struct dirent *entry;
  while(ok&&!state.cancelled.load()&&(entry=readdir(directory))){
    if(!strcmp(entry->d_name,".")||!strcmp(entry->d_name,".."))continue;
    ok=copyTree(joinPath(source,entry->d_name),joinPath(destination,entry->d_name),state);
  }
  if(closedir(directory)!=0&&ok){setTransferDetail(state,{},"Could not close a source folder");ok=false;}
  return ok&&!state.cancelled.load();
}

static bool enoughFreeSpace(const std::string &folder,std::uint64_t bytes){
  struct statvfs info{};
  if(statvfs(folder.c_str(),&info)!=0||!info.f_frsize)return true;
  return bytes<=static_cast<std::uint64_t>(info.f_bavail)*info.f_frsize;
}

static bool executePaste(const std::string &folder){
  if(g_fileClipboard.path.empty())return false;
  struct stat sourceInfo{};
  if(lstat(g_fileClipboard.path.c_str(),&sourceInfo)!=0){
    modalMessageStatic("Paste failed",{"The copied item is no longer available."});g_fileClipboard={};return false;
  }
  const std::string destination=joinPath(folder,fileNameOf(g_fileClipboard.path));
  if(pathIdentity(destination)==pathIdentity(g_fileClipboard.path)||
     (S_ISDIR(sourceInfo.st_mode)&&pathAtOrBelow(destination,g_fileClipboard.path))){
    modalMessageStatic("Paste failed",{"The destination cannot be inside the source."});return false;
  }
  struct stat destinationInfo{};const bool exists=lstat(destination.c_str(),&destinationInfo)==0;
  if(exists&&S_ISDIR(sourceInfo.st_mode)){
    modalMessage("Folder already exists",{uiText("Choose another destination or rename the folder first."),destination});return false;
  }
  if(exists&&!S_ISREG(destinationInfo.st_mode)){
    modalMessageStatic("Paste failed",{"The destination is not a regular file."});return false;
  }
  if(exists&&!confirmBox("Replace existing file?",{fileNameOf(destination),"",uiText("The existing file will be replaced.")}))return false;

  const bool sameDevice=deviceOf(g_fileClipboard.path)==deviceOf(destination);
  if(g_fileClipboard.move&&sameDevice){
    const std::string backup=destination+".nx-old";bool preserved=false;
    if(exists){
      struct stat backupInfo{};
      if(lstat(backup.c_str(),&backupInfo)==0||rename(destination.c_str(),backup.c_str())!=0){
        modalMessageStatic("Move failed",{"Could not preserve the existing destination."});return false;
      }
      preserved=true;
    }
    if(rename(g_fileClipboard.path.c_str(),destination.c_str())==0){
      if(preserved)remove(backup.c_str());
      replaceFavoritePathPrefix(g_fileClipboard.path,destination);g_fileClipboard={};
      toastStatic("Move complete");return true;
    }
    if(preserved)rename(backup.c_str(),destination.c_str());
  }

  TransferState state;setTransferDetail(state,"Preparing transfer...");
  bool ok=false;std::atomic<bool> complete{false};
  appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad);
  std::thread worker([&](){
    ok=measureTree(g_fileClipboard.path,state);
    if(ok&&!state.cancelled.load()&&!enoughFreeSpace(folder,state.total.load())){
      setTransferDetail(state,{},"The destination does not have enough available space");ok=false;
    }
    if(ok&&!state.cancelled.load())ok=copyTree(g_fileClipboard.path,destination,state);
    complete.store(true,std::memory_order_release);
  });
  while(!complete.load(std::memory_order_acquire)){transferFrame(state);waitForNextFrame();}
  worker.join();appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
  if(!ok&&S_ISDIR(sourceInfo.st_mode))removeTreeInternal(destination);
  if(ok&&g_fileClipboard.move){
    if(removeTreeInternal(g_fileClipboard.path))replaceFavoritePathPrefix(g_fileClipboard.path,destination);
    else {modalMessageStatic("Move incomplete",{"The copy completed, but the original could not be removed completely.","Review both locations before trying again."});ok=false;}
  }
  if(ok){if(g_fileClipboard.move)g_fileClipboard={};toastStatic("Transfer complete");}
  else if(state.cancelled.load()){toastStatic("Transfer cancelled");}
  else {const std::string error=transferError(state);modalMessage("Transfer failed",{error.empty()?uiText("The file transfer could not be completed."):error});}
  return ok;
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

static bool validSmbSubpath(const std::string &path){
  if(path.find(':')!=std::string::npos||path.find('\\')!=std::string::npos)return false;
  size_t start=0;
  while(start<=path.size()){
    const size_t slash=path.find('/',start);
    const std::string part=path.substr(start,slash==std::string::npos?std::string::npos:slash-start);
    if(part=="."||part=="..")return false;
    if(slash==std::string::npos)break;
    start=slash+1;
  }
  return true;
}

static bool editSmbShare(Vita3KLauncher::Storage::SmbShare &share,bool creating){
  using Vita3KLauncher::Storage::SmbShare;
  SmbShare edited=share;
  if(creating){edited.id=nextSmbId();edited.auto_mount=true;}
  constexpr int saveRow=8,rowCount=9;
  int sel=0;
  auto clean=[&](){
    edited.name=trim(edited.name);edited.server=trim(edited.server);
    edited.share=trim(edited.share);edited.path=trim(edited.path);
    edited.user=trim(edited.user);edited.domain=trim(edited.domain);
    if(edited.server.rfind("smb://",0)==0)edited.server.erase(0,6);
    while(!edited.server.empty()&&edited.server.back()=='/')edited.server.pop_back();
    std::replace(edited.share.begin(),edited.share.end(),'\\','/');
    std::replace(edited.path.begin(),edited.path.end(),'\\','/');
    while(!edited.share.empty()&&edited.share.front()=='/')edited.share.erase(edited.share.begin());
    while(!edited.share.empty()&&edited.share.back()=='/')edited.share.pop_back();
    while(!edited.path.empty()&&edited.path.front()=='/')edited.path.erase(edited.path.begin());
    while(!edited.path.empty()&&edited.path.back()=='/')edited.path.pop_back();
  };
  auto validate=[&](){
    clean();
    if(edited.id.empty()){modalMessageStatic("SMB limit reached",{"No free SMB device identifier is available."});return false;}
    if(edited.name.empty()){modalMessageStatic("Display name required",{"Enter a name used to identify this share in Vita3K."});return false;}
    if(edited.server.empty()||edited.server.find('/')!=std::string::npos||edited.server.find('\\')!=std::string::npos){
      modalMessageStatic("Invalid SMB server",{"Enter only a host name or IP address.","Example: 192.168.1.20"});return false;
    }
    if(edited.share.empty()||edited.share.find('/')!=std::string::npos||!validSmbSubpath(edited.share)||!validSmbSubpath(edited.path)){
      modalMessageStatic("Invalid shared folder",{"Enter the Windows share name separately from its optional start folder.","The path cannot contain . or .. components."});return false;
    }
    return true;
  };
  auto editText=[&](int field){
    char buffer[512];const char *title="SMB value";const std::string *value=nullptr;bool password=false,allowEmpty=false;
    switch(field){
      case 0:title="Display name";value=&edited.name;break;
      case 1:title="Server or IP address";value=&edited.server;break;
      case 2:title="Shared folder";value=&edited.share;break;
      case 3:title="Optional start folder";value=&edited.path;allowEmpty=true;break;
      case 4:title="Username (optional)";value=&edited.user;allowEmpty=true;break;
      case 5:title="Password (optional)";value=&edited.password;password=true;allowEmpty=true;break;
      case 6:title="Domain (optional)";value=&edited.domain;allowEmpty=true;break;
      default:return;
    }
    if(promptTextAdvanced(title,value->c_str(),buffer,sizeof(buffer),password,allowEmpty)){
      switch(field){
        case 0:edited.name=buffer;break;case 1:edited.server=buffer;break;
        case 2:edited.share=buffer;break;case 3:edited.path=buffer;break;
        case 4:edited.user=buffer;break;case 5:edited.password=buffer;break;
        case 6:edited.domain=buffer;break;
      }
    }
  };
  beginScreenFx();
  for(;;){
    if(!beginUiFrame())return false;
    SDL_Event event;navRepeat();
    while(pollUiEvent(event)){
      pumpStick(event);int tx=0,ty=0;TouchKind touch=touchFeed(event,&tx,&ty);
      const int rowHeight=settingsRowH(),start=settingsListY();
      if(touch==TOUCH_TAP){
        if(ty<topBarH()||ty>=SH-40)return false;
        for(int row=0;row<rowCount;row++)if(ty>=start+row*rowHeight&&ty<start+(row+1)*rowHeight){
          sel=row;SDL_Event press{};press.type=SDL_CONTROLLERBUTTONDOWN;press.cbutton.button=BTN_CONFIRM;SDL_PushEvent(&press);break;
        }
        continue;
      }
      if(event.type!=SDL_CONTROLLERBUTTONDOWN)continue;
      if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_UP)sel=(sel+rowCount-1)%rowCount;
      else if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_DOWN)sel=(sel+1)%rowCount;
      else if(event.cbutton.button==BTN_CANCEL)return false;
      else if(event.cbutton.button==BTN_CONFIRM){
        if(sel<7)editText(sel);
        else if(sel==7)edited.auto_mount=!edited.auto_mount;
        else if(validate()){share=std::move(edited);return true;}
        beginScreenFx();
      } else if(event.cbutton.button==BTN_SETTINGS){
        static const char *help[rowCount]={
          "Friendly name shown by Vita3K.","Computer name or IP address; do not include smb://.",
          "The exported Windows or Samba share name.","Optional folder opened inside the share.",
          "Leave empty for guest access.","Stored locally in launcher.ini; leave empty for guest access.",
          "Optional Windows domain or workgroup.","Connect this share when the launcher starts.",
          "Validate and save this network share."};
        showHelpCard("SMB network share",sel==saveRow?"Save share":"Connection setting","SMB configuration",help[sel],nullptr,"Library & storage");
        beginScreenFx();
      }
    }

    clean();clearUiBackground();drawLocalizedHeader(creating?"Add SMB share":"Edit SMB share",nullptr);
    int columnX,columnWidth,labelX,valueX;listCol(&columnX,&columnWidth,&labelX,&valueX);
    const int rowHeight=settingsRowH(),start=settingsListY();
    glassPanel(columnX-12,start-10,columnWidth+24,rowCount*rowHeight+18);
    const int inset=g_launcherPortrait?portraitRowInset():2;
    drawRowHighlight(columnX,start+sel*rowHeight+inset,columnWidth,rowHeight-inset*2);
    const char *labels[rowCount]={"Display name","Server","Shared folder","Start folder","Username","Password","Domain","Connect at startup","Save share"};
    std::string masked=edited.password.empty()?"Not set":std::string(std::min<size_t>(edited.password.size(),12),'*');
    const char *values[rowCount]={edited.name.c_str(),edited.server.c_str(),edited.share.c_str(),edited.path.empty()?"Root":edited.path.c_str(),
      edited.user.empty()?"Guest":edited.user.c_str(),masked.c_str(),edited.domain.empty()?"Default":edited.domain.c_str(),"",">"};
    for(int row=0;row<rowCount;row++)drawSettingsRowText(labels[row],values[row],start+row*rowHeight,columnWidth,labelX,valueX,row==sel,
      row==sel?COL_VAL:COL_TXT,row==sel?COL_VAL:COL_DIM,false,rowHeight,row==7?rowSwitch(edited.auto_mount):RowSwitch::None);
    FootItem footer[]={{"A","Edit"},{"X","Help"},{"B","Back"}};
    drawFooterHints(footer,3,SH-26);drawFadeIn();presentUi();waitForNextFrame();
  }
}

static void networkSharesScreen(){
  using namespace Vita3KLauncher::Storage;
  int sel=0,top=0;
  for(;;){
    auto shares=loadSmbSharesFromStore();const int count=1+(int)shares.size();
    const int listY=settingsListY(),rowHeight=g_launcherPortrait?settingsRowH():60;
    const int visible=std::max(1,(SH-listY-settingsFooterReserve())/rowHeight);
    sel=std::max(0,std::min(sel,count-1));if(sel<top)top=sel;if(sel>=top+visible)top=sel-visible+1;
    bool rebuild=false;
    while(!rebuild){
      if(!beginUiFrame())return;
      const auto drawPage = [&] {
        clearUiBackground();
        const std::string summary=std::to_string(shares.size())+(shares.size()==1?" saved share":" saved shares");
        drawLocalizedHeader("SMB network shares",summary.c_str());
        for(int row=0;row<visible&&top+row<count;row++){
          const int index=top+row,slot=listY+row*rowHeight;const bool current=index==sel;
          if(current){drawRowHighlight(54,slot+2,SW-108,rowHeight-4);}
          if(index==0)drawText(g_font,80,slot+(rowHeight-fontHeight(g_font))/2,"[ Add SMB share ]",current?COL_VAL:COL_HI);
          else {
            const auto &share=shares[index-1];const SmbConnectionState state=GetSmbConnectionState(share.id);
            const bool mounted=state==SmbConnectionState::Connected;
            const std::string address="smb://"+share.server+"/"+share.share+(share.path.empty()?std::string{}:"/"+share.path);
            drawText(g_font,80,slot+4,fittedText(g_font,share.name,SW/2).c_str(),current?COL_VAL:COL_TXT);
            const char *status=mounted?"Connected":state==SmbConnectionState::Connecting?"Connecting":
              state==SmbConnectionState::Reconnecting?"Reconnecting":state==SmbConnectionState::Failed?"Connection failed":
              (share.auto_mount?"Disconnected - auto":"Disconnected");
            drawTextR(g_font_sm,SW-80,slot+8,status,mounted?(SDL_Color){120,220,120,255}:COL_DIM);
            drawText(g_font_sm,80,slot+34,fittedText(g_font_sm,address,SW-160).c_str(),COL_DIM);
          }
        }
        FootItem footer[]={{"A","Select"},{"B","Back"}};
        drawFooterHints(footer,2,SH-26);drawFadeIn();
      };
      SDL_Event event;navRepeat();
      while(pollUiEvent(event)){
        pumpStick(event);int tx=0,ty=0;TouchKind touch=touchFeed(event,&tx,&ty);
        if(touchScrollList(touch,sel,top,count,visible))continue;
        if(touch==TOUCH_TAP){
          if(ty>=SH-40)return;
          for(int row=0;row<visible&&top+row<count;row++)if(ty>=listY+row*rowHeight&&ty<listY+(row+1)*rowHeight){
            sel=top+row;SDL_Event press{};press.type=SDL_CONTROLLERBUTTONDOWN;press.cbutton.button=BTN_CONFIRM;SDL_PushEvent(&press);break;
          }
          continue;
        }
        if(event.type!=SDL_CONTROLLERBUTTONDOWN)continue;
        if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_UP)sel=(sel+count-1)%count;
        else if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_DOWN)sel=(sel+1)%count;
        else if(event.cbutton.button==BTN_CANCEL)return;
        else if(event.cbutton.button==BTN_CONFIRM){
          if(sel==0){
            if(shares.size()>=8){toastStatic("Maximum of 8 SMB shares");continue;}
            SmbShare share;
            if(editSmbShare(share,true)){
              shares.push_back(share);saveSmbShares(shares);
              if(g_networkReady){std::string error;if(!mountSmbWithUi(share,false,error))modalMessage("SMB connection failed",{error});}
              else modalMessageStatic("Network unavailable",{"The share was saved, but network services could not be initialized."});
              sel=(int)shares.size();rebuild=true;
            }
          } else {
            SmbShare &share=shares[sel-1];const bool registered=IsSmbMounted(share.id);
            const SmbConnectionState state=GetSmbConnectionState(share.id);
            const bool mounted=state==SmbConnectionState::Connected;
            const char *actions[]={mounted?"Disconnect":(registered?"Reconnect":"Connect"),"Edit","Toggle connect at startup","Remove"};
            const int action=dropdown({{54,listY+(sel-top)*rowHeight,SW-108,rowHeight},drawPage},actions,4,-1,true);
            if(action==0){
              std::string error;
              if(mounted){if(!UnmountSmb(share.id,&error))modalMessage("SMB disconnect failed",{error});}
              else if(registered){if(!mountSmbWithUi(share,true,error))modalMessage("SMB reconnect failed",{error});}
              else if(!g_networkReady)modalMessageStatic("Network unavailable",{"Network services could not be initialized."});
              else if(!mountSmbWithUi(share,false,error))modalMessage("SMB connection failed",{error});
              rebuild=true;
            } else if(action==1){
              SmbShare edited=share;
              if(editSmbShare(edited,false)){
                std::string error;
                if(registered&&!UnmountSmb(share.id,&error)){modalMessage("SMB disconnect failed",{error});continue;}
                share=std::move(edited);saveSmbShares(shares);
                if((registered||share.auto_mount)&&g_networkReady&&!mountSmbWithUi(share,false,error))modalMessage("SMB connection failed",{error});
                rebuild=true;
              }
            } else if(action==2){share.auto_mount=!share.auto_mount;saveSmbShares(shares);rebuild=true;}
            else if(action==3&&confirmBox("Remove SMB share?",{share.name,"",uiText("No files on the server will be deleted.")})){
              std::string error;
              if(registered&&!UnmountSmb(share.id,&error)){modalMessage("SMB disconnect failed",{error});continue;}
              const std::string root=SmbRootPath(share.id);shares.erase(shares.begin()+sel-1);saveSmbShares(shares);
              removeFavoritePathsBelow(root);sel=std::max(0,sel-1);rebuild=true;
            }
          }
        }
      }
      if(rebuild)break;
      drawPage();
      presentUi();waitForNextFrame();
    }
  }
}

static bool ensurePathMounted(const std::string &path){
  for(const auto &share:loadSmbSharesFromStore()){
    const std::string root=Vita3KLauncher::Storage::SmbRootPath(share.id);
    if(pathAtOrBelow(path,root)){
      if(Vita3KLauncher::Storage::IsSmbMounted(share.id))return true;
      if(!g_networkReady){modalMessageStatic("Network unavailable",{"Network services could not be initialized."});return false;}
      std::string error;
      if(mountSmbWithUi(share,false,error))return true;
      modalMessage("SMB connection failed",{share.name,error});return false;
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
  long long size=0;
  std::string storageId;
  BrowserItem()=default;
  BrowserItem(std::string itemLabel,std::string itemPath,BrowserItemKind itemKind,
              bool isDirectory,long long itemSize,std::string id={})
    :label(std::move(itemLabel)),path(std::move(itemPath)),kind(itemKind),
     directory(isDirectory),size(itemSize),storageId(std::move(id)){}
};

static std::vector<BrowserItem> browserItems(const std::string &current,bool &opened,bool imageOnly=false){
  std::vector<BrowserItem> items;opened=true;
  if(current.empty()){
    items.push_back({"SD card","sdmc:/",BrowserItemKind::Location,true,0,{}});
    for(const auto &usb:Vita3KLauncher::Storage::ListUsbLocations())
      items.push_back({usb.label,usb.path,BrowserItemKind::Location,true,0,usb.id});
    for(const auto &share:loadSmbSharesFromStore()){
      const bool mounted=Vita3KLauncher::Storage::IsSmbMounted(share.id);
      const std::string label="SMB - "+(share.name.empty()?share.share:share.name)+(mounted?"":" (disconnected)");
      items.push_back({label,Vita3KLauncher::Storage::SmbBrowsePath(share),BrowserItemKind::Smb,true,0});
    }
    for(const auto &favorite:loadFavoriteFolders())
      items.push_back({"Pinned - "+favorite,favorite,BrowserItemKind::Location,true,0});
    items.push_back({"Manage SMB shares","",BrowserItemKind::ManageSmb,true,0});
    return items;
  }
  if(!imageOnly&&!g_fileClipboard.path.empty())items.push_back({std::string("[ Paste ")+(g_fileClipboard.move?"moved":"copied")+" item here ]",current,BrowserItemKind::Paste,true,0});
  if(!imageOnly){
    auto favorites=loadFavoriteFolders();
    const bool pinned=std::any_of(favorites.begin(),favorites.end(),[&](const std::string &path){return pathIdentity(path)==pathIdentity(current);});
    items.push_back({pinned?"[ Unpin this folder ]":"[ Pin this folder ]",current,BrowserItemKind::Favorite,true,0});
  }
  items.push_back({"[ .. locations / parent ]",parentFolder(current),BrowserItemKind::Up,true,0});
  DIR *directory=opendir(current.c_str());
  if(!directory){opened=false;return items;}
  std::vector<BrowserItem> entries;struct dirent *entry;
  while((entry=readdir(directory))){
    if(!strcmp(entry->d_name,".")||!strcmp(entry->d_name,".."))continue;
    const std::string path=joinPath(current,entry->d_name);struct stat info{};
    bool isDirectory=entry->d_type==DT_DIR;
    if(entry->d_type==DT_UNKNOWN||entry->d_type==DT_LNK){if(stat(path.c_str(),&info)!=0)continue;isDirectory=S_ISDIR(info.st_mode);}
    else if(!isDirectory&&stat(path.c_str(),&info)!=0)continue;
    if(imageOnly&&!isDirectory){
      const size_t dot=path.find_last_of('.');std::string extension=dot==std::string::npos?std::string{}:path.substr(dot);
      std::transform(extension.begin(),extension.end(),extension.begin(),[](unsigned char value){return (char)std::tolower(value);});
      if(extension!=".png"&&extension!=".jpg"&&extension!=".jpeg"&&extension!=".webp"&&extension!=".bmp")continue;
    }
    entries.push_back({std::string(entry->d_name)+(isDirectory?"/":""),path,
      isDirectory?BrowserItemKind::Directory:BrowserItemKind::File,isDirectory,isDirectory?0:(long long)info.st_size});
  }
  closedir(directory);
  std::sort(entries.begin(),entries.end(),[](const BrowserItem &left,const BrowserItem &right){
    if(left.directory!=right.directory)return left.directory>right.directory;
    return strcasecmp(left.label.c_str(),right.label.c_str())<0;
  });
  items.insert(items.end(),std::make_move_iterator(entries.begin()),std::make_move_iterator(entries.end()));
  return items;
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
  if(item.kind!=BrowserItemKind::File)return false;
  struct stat info{};
  if(stat(item.path.c_str(),&info)!=0||!S_ISREG(info.st_mode)||info.st_size<=0){
    modalMessageStatic("File unavailable",{"The selected file is no longer available."});return false;
  }
  ImportFileType type;
  if(importFileType(item.label,ImportKind::PackageLicense,&type)){
    return stagePackageOrLicense({item.path,fileNameOf(item.path),parentFolder(item.path),(long long)info.st_size,type});
  }
  if(importFileType(item.label,ImportKind::FirmwarePup,&type)){
    return stageFirmwarePup({item.path,fileNameOf(item.path),parentFolder(item.path),(long long)info.st_size,type});
  }
  return false;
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
static bool installBrowserFolder(const BrowserItem &item){
  if(item.kind!=BrowserItemKind::Directory)return false;
  if(remove(INSTALL_ZRIF)!=0&&errno!=ENOENT){
    modalMessageStatic("Import failed",{"A stale zRIF request could not be removed."});return false;
  }
  if(!writeAtomicText(INSTALL_TARGET,item.path+"\n")){
    modalMessageStatic("Import failed",{"The one-shot installer request could not be written."});return false;
  }
  toastStatic("Starting Vita3K installer");
  g_pendingInstall=true;return true;
}

static bool browserActions(const BrowserItem &item,const DropdownAnchor &anchor){
  if(item.kind!=BrowserItemKind::Directory&&item.kind!=BrowserItemKind::File)return false;
  enum Action{Install,Copy,Move,Rename,Pin};
  std::vector<Action> actions;std::vector<std::string> labels;
  ImportFileType importType;bool installable=false;
  if(item.kind==BrowserItemKind::File){
    if(importFileType(item.label,ImportKind::PackageLicense,&importType)){
      installable=true;actions.push_back(Install);
      labels.push_back(importType==ImportFileType::Package?"Install Vita package"
        :importType==ImportFileType::Archive?(fileExtensionLower(item.path)==".vpk"?"Install Vita app (VPK)":"Install Vita archive")
        :"Install Vita license");
    } else if(importFileType(item.label,ImportKind::FirmwarePup,&importType)){
      installable=true;actions.push_back(Install);labels.push_back("Use as Vita firmware");
    }
  } else if(item.kind==BrowserItemKind::Directory&&browserFolderIsVitaContent(item.path)){
    installable=true;actions.push_back(Install);labels.push_back("Install Vita content (folder)");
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
  const int selected=dropdown(anchor,choices.data(),(int)choices.size(),-1,true);
  if(selected<0||selected>=(int)actions.size())return false;
  switch(actions[selected]){
    case Install:return installable&&(item.kind==BrowserItemKind::Directory?installBrowserFolder(item):installBrowserFile(item));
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
      replaceFavoritePathPrefix(item.path,destination);toastStatic("Renamed");return true;
    }
    case Pin:return toggleFavorite(item.path);
  }
  return false;
}

static bool runFileBrowser(std::string *selectedImage=nullptr,const std::string &start={}){
  const bool imageMode=selectedImage!=nullptr;
  std::string current=normalizeLocationPath(start);if(!current.empty()&&!ensurePathMounted(current))current.clear();int sel=0,top=0;
  std::uint64_t usbGeneration=Vita3KLauncher::Storage::UsbStatusGeneration();
  for(;;){
    bool opened=false;auto items=browserItems(current,opened,imageMode);
    if(!opened){modalMessage("Folder unavailable",{current,"",uiText("The device may be disconnected.")});current.clear();sel=top=0;continue;}
    const int rowHeight=g_launcherPortrait?settingsRowH():48,listY=settingsListY();
    const int count=(int)items.size(),visible=std::max(1,(SH-listY-settingsFooterReserve())/rowHeight);
    if(!count){current.clear();continue;}
    sel=std::max(0,std::min(sel,count-1));if(sel<top)top=sel;if(sel>=top+visible)top=sel-visible+1;
    bool rebuild=false;
    while(!rebuild){
      if(!beginUiFrame())return false;
      const std::uint64_t generation=Vita3KLauncher::Storage::UsbStatusGeneration();
      if(generation!=usbGeneration){
        usbGeneration=generation;
        if(!current.empty()&&isUsbStoragePath(current)){
          DIR *test=opendir(current.c_str());
          if(test)closedir(test);else {modalMessageStatic("USB storage removed",{"The current USB device was disconnected."});current.clear();sel=top=0;rebuild=true;continue;}
        } else if(current.empty()){rebuild=true;continue;}
      }
      const auto drawPage = [&] {
        clearUiBackground();drawLocalizedHeader(imageMode?"Select local cover":"File manager",current.empty()?"Locations":current.c_str());
        int columnX,columnWidth,labelX,valueX;listCol(&columnX,&columnWidth,&labelX,&valueX);
        glassPanel(columnX-12,listY-10,columnWidth+24,std::min(count,visible)*rowHeight+18);
        for(int row=0;row<visible&&top+row<count;row++){
          const int index=top+row,slot=listY+row*rowHeight;const bool selected=index==sel;const BrowserItem &item=items[index];
          if(selected){drawRowHighlight(columnX,slot+2,columnWidth,rowHeight-4);}
          const SDL_Color base=(item.kind==BrowserItemKind::Paste||item.kind==BrowserItemKind::Favorite)?COL_HI:(item.directory?COL_TXT:(SDL_Color){120,220,120,255});
          const int rightSpace=item.kind==BrowserItemKind::File?150:20;
          const int nameY=slot+(rowHeight-fontHeight(g_font))/2,nameWidth=valueX-labelX-rightSpace;
          if(selected)drawScrollTextL(g_font,labelX,nameY,nameWidth,item.label.c_str(),COL_VAL);
          else drawText(g_font,labelX,nameY,ellipsizedText(g_font,item.label,nameWidth).c_str(),base);
          if(item.kind==BrowserItemKind::File){const std::string size=browseFmtSize(item.size);drawTextR(g_font_sm,valueX,slot+(rowHeight-fontHeight(g_font_sm))/2,size.c_str(),selected?COL_VAL:COL_DIM);}
        }
        if(imageMode){
          FootItem footer[]={{"A","Open / Select"},{"B","Back"}};
          drawFooterHints(footer,2,SH-26);
        }else if(current.empty()&&!items[sel].storageId.empty()){
          FootItem footer[]={{"A","Open"},{"+","Safely eject"},{"B","Back"}};
          drawFooterHints(footer,3,SH-26);
        }else{
          FootItem footer[4]={{"A","Select"}};int hintCount=1;
          if(items[sel].kind==BrowserItemKind::File||items[sel].kind==BrowserItemKind::Directory)
            footer[hintCount++]={"X","Actions"};
          if(!current.empty()&&!g_fileClipboard.path.empty())footer[hintCount++]={"Y","Paste"};
          footer[hintCount++]={"B","Back"};
          drawFooterHints(footer,hintCount,SH-26);
        }
        drawFadeIn();
      };
      SDL_Event event;navRepeat();
      while(pollUiEvent(event)){
        pumpStick(event);int tx=0,ty=0;TouchKind touch=touchFeed(event,&tx,&ty);
        if(touchScrollList(touch,sel,top,count,visible))continue;
        if(touch==TOUCH_TAP){
          if(ty>=SH-40)return g_pendingInstall;
          for(int row=0;row<visible&&top+row<count;row++)if(ty>=listY+row*rowHeight&&ty<listY+(row+1)*rowHeight){
            sel=top+row;SDL_Event press{};press.type=SDL_CONTROLLERBUTTONDOWN;press.cbutton.button=BTN_CONFIRM;SDL_PushEvent(&press);break;
          }
          continue;
        }
        if(event.type!=SDL_CONTROLLERBUTTONDOWN)continue;
        if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_UP)sel=(sel+count-1)%count;
        else if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_DOWN)sel=(sel+1)%count;
        else if(event.cbutton.button==BTN_CANCEL){if(current.empty())return g_pendingInstall;current=parentFolder(current);sel=top=0;rebuild=true;}
        else if(event.cbutton.button==SDL_CONTROLLER_BUTTON_START){
          const BrowserItem &selected=items[sel];
          if(current.empty()&&!selected.storageId.empty()){
            if(confirmBox("Safely eject USB?",{selected.label,uiText("Close files using this drive before ejecting.")})){
              std::string error;
              if(Vita3KLauncher::Storage::SafelyEjectUsb(selected.storageId,&error)){
                toastStatic("USB drive can now be removed");rebuild=true;
              } else modalMessage("USB eject failed",{error});
            }
            beginScreenFx();
          }
          if(g_pendingInstall)return true;
        }
        else if(event.cbutton.button==BTN_SETTINGS&&!imageMode){
          const BrowserItem &selected=items[sel];
          if(browserActions(selected,settingsDropdownAnchor(listY+(sel-top)*rowHeight,rowHeight,drawPage)))rebuild=true;
          if(g_pendingInstall)return true;
        }
        else if(event.cbutton.button==SDL_CONTROLLER_BUTTON_X&&!imageMode&&!current.empty()&&!g_fileClipboard.path.empty()){executePaste(current);rebuild=true;}
        else if(event.cbutton.button==BTN_CONFIRM){
          const BrowserItem item=items[sel];
          if(item.kind==BrowserItemKind::Paste){executePaste(current);rebuild=true;}
          else if(item.kind==BrowserItemKind::Favorite){toggleFavorite(current);rebuild=true;}
          else if(item.kind==BrowserItemKind::Up){current=item.path;sel=top=0;rebuild=true;}
          else if(item.kind==BrowserItemKind::ManageSmb){networkSharesScreen();sel=top=0;rebuild=true;}
          else if(item.kind==BrowserItemKind::Directory){current=item.path;sel=top=0;rebuild=true;}
          else if(item.kind==BrowserItemKind::Location||item.kind==BrowserItemKind::Smb){
            if(ensurePathMounted(item.path)){
              DIR *test=opendir(item.path.c_str());
              if(test){closedir(test);current=item.path;sel=top=0;rebuild=true;}
              else modalMessage("Location unavailable",{item.path});
            }
          } else if(item.kind==BrowserItemKind::File){
            if(imageMode){*selectedImage=item.path;return false;}
            if(browserActions(item,settingsDropdownAnchor(listY+(sel-top)*rowHeight,rowHeight,drawPage)))rebuild=true;
            if(g_pendingInstall)return true;
          }
        }
        if(sel<top)top=sel;
        if(sel>=top+visible)top=sel-visible+1;
      }
      if(rebuild)break;
      drawPage();
      presentUi();waitForNextFrame();
    }
  }
}

static bool runFileManager(){return runFileBrowser();}

static std::string browseCoverImage(const std::string &start){
  std::string selected;runFileBrowser(&selected,start);return selected;
}

static void launcherSettingsScreen() {
  static int savedSelection=0;
  const int optionCount=(int)(sizeof(S_launcher)/sizeof(Opt));
  const int listCount=optionCount;
  const int updateRow=listCount,selectionCount=listCount+1;
  int sel=std::max(0,std::min(savedSelection,selectionCount-1)),top=0;
  auto applyChange=[&](){
    const std::string previousLanguage(LauncherLocalization::CurrentLanguage());
    LauncherLocalization::SetLanguage(storeGet(g_global,"Wrapper/Language","system"));
    if(previousLanguage!=LauncherLocalization::CurrentLanguage()&&!loadUiFonts())
      toastStatic("Could not load the system font.");
    else clearTextCaches();
    applyLauncherAppearance();
    const int requested=atoi(storeGet(g_global,"Wrapper/LauncherRotation","0"));
    if(!configureLauncherOrientation(requested)){
      storeSet(g_global,"Wrapper/LauncherRotation",std::to_string(g_launcherRotation).c_str());
      toastStatic("Could not change launcher orientation");
    }else{
      g_touch={};
      beginScreenFx();
    }
    uiAudioSetEnabled(strcmp(storeGet(g_global,"Wrapper/UiSounds","true"),"false")!=0);
  };
  auto finish=[&](){ savedSelection=sel; storeSave(g_global,LAUNCHER_INI); };
  beginScreenFx();
  for(;;){
    if(!beginUiFrame()){ finish(); return; }
    const auto drawPage = [&] {
      clearUiBackground();
      drawLocalizedHeader("Launcher",nullptr);
      int colX,colW,labelX,valX; listCol(&colX,&colW,&labelX,&valX);
      const int rowH=settingsRowH(),listY=settingsListY();
      const int visible=std::min(std::max(1,(SH-listY-190)/rowH),listCount);
      glassPanel(colX-12,listY-10,colW+24,visible*rowH+18);
      const int rowInset=g_launcherPortrait?portraitRowInset():1;
      if(sel<listCount){
        float target=(float)(listY+(sel-top)*rowH+rowInset);
        g_hy=(!g_uiAnimations||g_hy<0)?target:g_hy+(target-g_hy)*0.30f;
        drawRowHighlight(colX,(int)g_hy,colW,rowH-rowInset*2);
      }
      for(int row=0;row<visible&&top+row<listCount;row++){
        int index=top+row,slotY=listY+row*rowH;bool current=index==sel;
        char value[96]; optValue(S_launcher[index],value,sizeof(value));
        const std::string_view label=LauncherLocalization::Translate(S_launcher[index].label);
        drawSettingsRowText(label.data(),value,slotY,colW,labelX,valX,current,
          current?COL_VAL:COL_TXT,current?COL_VAL:COL_DIM,false,0,optionSwitch(S_launcher[index]));
      }
      const int buttonWidth=std::min(500,SW-80),buttonHeight=58;
      const int buttonX=(SW-buttonWidth)/2;
      const int buttonY=std::min(SH-buttonHeight-104,listY+visible*rowH+24);
      const bool updateSelected=sel==updateRow;
      drawButtonPanel(buttonX,buttonY,buttonWidth,buttonHeight,updateSelected);
      drawTextC(g_font,SW/2,buttonY+(buttonHeight-fontHeight(g_font))/2,
                "Check for Updates",updateSelected?COL_VAL:COL_TXT);
      const std::string status=launcherUpdateStatusText();
      drawTextC(g_font_sm,SW/2,buttonY+buttonHeight+8,status.c_str(),updateSelected?COL_VAL:COL_DIM);
      FootItem helpFooter[4]={{"A","Choose"},{"X","Help"}};int hintCount=2;
      if(sel<optionCount&&canResetOption(S_launcher[sel]))helpFooter[hintCount++]={"Y","Reset"};
      helpFooter[hintCount++]={"B","Back"};
      drawFooterHints(helpFooter,hintCount,SH-26);
      drawFadeIn();
    };
    SDL_Event event; navRepeat();
    while(pollUiEvent(event)){
      pumpStick(event);
      int tx=0,ty=0; TouchKind touch=touchFeed(event,&tx,&ty);
      const int rowH=settingsRowH(),listY=settingsListY();
      const int visible=std::min(std::max(1,(SH-listY-190)/rowH),listCount);
      const int buttonWidth=std::min(500,SW-80),buttonHeight=58;
      const int buttonX=(SW-buttonWidth)/2;
      const int buttonY=std::min(SH-buttonHeight-104,listY+visible*rowH+24);
      if(touchScrollList(touch,sel,top,listCount,visible)) continue;
      if(touch==TOUCH_SWIPE_L&&sel<optionCount){ optAdjust(S_launcher[sel],-1); applyChange(); continue; }
      if(touch==TOUCH_SWIPE_R&&sel<optionCount){ optAdjust(S_launcher[sel],1); applyChange(); continue; }
      if(touch==TOUCH_TAP){
        if(ty<topBarH()||ty>=SH-40){ finish(); return; }
        if(tx>=buttonX&&tx<buttonX+buttonWidth&&ty>=buttonY&&ty<buttonY+buttonHeight){
          sel=updateRow;
          SDL_Event press{};press.type=SDL_CONTROLLERBUTTONDOWN;press.cbutton.button=BTN_CONFIRM;SDL_PushEvent(&press);
          continue;
        }
        for(int row=0;row<visible&&top+row<listCount;row++){
          int y=listY+row*rowH;
          if(ty>=y&&ty<y+rowH){
            sel=top+row;
            SDL_Event press{}; press.type=SDL_CONTROLLERBUTTONDOWN; press.cbutton.button=BTN_CONFIRM; SDL_PushEvent(&press);
            break;
          }
        }
        continue;
      }
      if(event.type!=SDL_CONTROLLERBUTTONDOWN) continue;
      if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_UP) sel=(sel+selectionCount-1)%selectionCount;
      else if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_DOWN) sel=(sel+1)%selectionCount;
      else if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_LEFT&&sel<optionCount){ optAdjust(S_launcher[sel],-1); applyChange(); }
      else if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_RIGHT&&sel<optionCount){ optAdjust(S_launcher[sel],1); applyChange(); }
      else if(event.cbutton.button==BTN_CONFIRM){
        if(sel==updateRow){ runUpdateScreen(); if(g_updateInstallExitRequested){finish();return;} beginScreenFx(); }
        else {
          const Opt &option=S_launcher[sel];
          if(option.type==OT_TEXT){
            char value[1024];
            if(promptTextAdvanced(option.label,iniGet(option.key,option.def),value,sizeof(value),false,true))
              iniSet(option.key,value);
            beginScreenFx();
          }
          else if(option.type==OT_CHOICE&&option.nch>2){ optChoosePopup(option,settingsDropdownAnchor(settingsListY()+(sel-top)*settingsRowH(),settingsRowH(),drawPage)); }
          else optAdjust(option,1);
          applyChange();
        }
      } else if(event.cbutton.button==BTN_SETTINGS){
        if(sel<optionCount) showOptionHelp("Launcher",S_launcher[sel],"Launcher setting");
        else showHelpCard("Launcher","Check for Updates","Launcher updates",
#ifdef __SWITCH2__
          "Checks NaGaa95/Vita3K-nx releases, displays their notes, verifies the exact Vita3K-NX2.nro asset (the Switch 2 build), and replaces this launcher transactionally.",nullptr,"Launcher action");
#else
          "Checks NaGaa95/Vita3K-nx releases, displays their notes, verifies the exact Vita3K.nro asset, and replaces this launcher transactionally.",nullptr,"Launcher action");
#endif
        beginScreenFx();
      } else if(event.cbutton.button==SDL_CONTROLLER_BUTTON_X&&sel<optionCount){
        if(resetOption(S_launcher[sel])){applyChange();toastStatic("Setting reset to default");}
      } else if(event.cbutton.button==BTN_CANCEL){ finish(); return; }
      if(sel<listCount){if(sel<top)top=sel;if(sel>=top+visible)top=sel-visible+1;}
    }

    drawPage(); presentUi(); waitForNextFrame();
  }
}

// Optional modules fetched from GitHub. Not firmware and not shipped with the
// launcher: a title that wants one simply fails without it, so what each row
// reports is whether the file is on the card, not whether a download ever ran.
static void homebrewModulesScreen(){
  static int savedSelection=0;
  const int rowCount=modules_count();
  const int rowHeight=g_launcherPortrait?settingsRowH():64;
  const int startY=std::max(settingsListY(),topBarH()+36);
  int sel=std::max(0,std::min(savedSelection,rowCount-1));
  modules_refresh();

  auto installRow=[&](){
    const ModuleEntry &entry=modules_entry(sel);
    std::atomic_bool cancel{false};
    drawSetupProgress(0,"Contacting GitHub",entry.repo,false);presentUi();
    std::string error;
    const int result=modules_install(sel,&cancel,error);
    modules_refresh();
    if(result==MODULE_OK)
      toast((std::string(entry.name)+" installed").c_str());
    else if(result==MODULE_UP_TO_DATE)
      toast((std::string(entry.name)+" is already up to date").c_str());
    else
      modalMessage(modules_error_text(result),
        {error.empty()?std::string("The module could not be installed."):error});
    beginScreenFx();
  };

  beginScreenFx();
  for(;;){
    if(!beginUiFrame()){savedSelection=sel;return;}
    SDL_Event event;navRepeat();
    while(pollUiEvent(event)){
      pumpStick(event);int tx=0,ty=0;TouchKind touch=touchFeed(event,&tx,&ty);
      if(touch==TOUCH_TAP){
        if(ty<topBarH()||ty>=SH-40){savedSelection=sel;return;}
        for(int row=0;row<rowCount;row++)if(ty>=startY+row*rowHeight&&ty<startY+(row+1)*rowHeight){sel=row;installRow();break;}
        continue;
      }
      if(event.type!=SDL_CONTROLLERBUTTONDOWN)continue;
      if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_UP)sel=(sel+rowCount-1)%rowCount;
      else if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_DOWN)sel=(sel+1)%rowCount;
      else if(event.cbutton.button==BTN_CONFIRM)installRow();
      else if(event.cbutton.button==BTN_SETTINGS){
        const ModuleEntry &entry=modules_entry(sel);
        showHelpCard("Homebrew modules",entry.name,"Optional module",entry.description,nullptr,entry.repo);
        beginScreenFx();
      } else if(event.cbutton.button==BTN_CANCEL){savedSelection=sel;return;}
    }

    clearUiBackground();drawLocalizedHeader("Homebrew modules",nullptr);
    int columnX,columnWidth,labelX,valueX;listCol(&columnX,&columnWidth,&labelX,&valueX);
    glassPanel(columnX-12,startY-10,columnWidth+24,rowCount*rowHeight+18);
    const int inset=g_launcherPortrait?portraitRowInset():2;
    float target=(float)(startY+sel*rowHeight+inset);
    g_hy=(!g_uiAnimations||g_hy<0)?target:g_hy+(target-g_hy)*0.30f;
    drawRowHighlight(columnX,(int)g_hy,columnWidth,rowHeight-inset*2);

    for(int row=0;row<rowCount;row++){
      const ModuleEntry &entry=modules_entry(row);
      const bool installed=modules_installed(row);
      const char *tag=modules_installed_tag(row);
      const std::string value=installed
        ?(tag&&*tag?std::string("Installed ")+tag:std::string("Installed"))
        :std::string("Not installed");
      // Green only ever means the file is on the card, so a failed install can
      // never read as a successful one.
      const SDL_Color installedColor{120,215,130,255};
      const SDL_Color valueColor=installed?installedColor:(row==sel?COL_VAL:COL_DIM);
      drawSettingsRowText(entry.name,value.c_str(),startY+row*rowHeight,columnWidth,labelX,valueX,
        row==sel,row==sel?COL_VAL:COL_TXT,valueColor,false,rowHeight);
    }
    FootItem footer[]={{"A","Install / update"},{"X","Help"},{"B","Back"}};
    drawFooterHints(footer,3,SH-26);drawFadeIn();presentUi();waitForNextFrame();
  }
}

static void libraryStorageScreen(){
  static int savedSelection=0;
  constexpr int rowCount=7;
  const int rowHeight=g_launcherPortrait?settingsRowH():64;
  const int startY=std::max(settingsListY(),topBarH()+36);
  int sel=std::max(0,std::min(savedSelection,rowCount-1));
    const auto drawPage = [&] {
      clearUiBackground();drawLocalizedHeader("Library & storage",nullptr);
      int columnX,columnWidth,labelX,valueX;listCol(&columnX,&columnWidth,&labelX,&valueX);
      glassPanel(columnX-12,startY-10,columnWidth+24,rowCount*rowHeight+18);
      const int inset=g_launcherPortrait?portraitRowInset():2;
      float target=(float)(startY+sel*rowHeight+inset);
      g_hy=(!g_uiAnimations||g_hy<0)?target:g_hy+(target-g_hy)*0.30f;
      drawRowHighlight(columnX,(int)g_hy,columnWidth,rowHeight-inset*2);
      const auto shares=loadSmbSharesFromStore();size_t mounted=0;
      for(const auto &share:shares)if(Vita3KLauncher::Storage::IsSmbMounted(share.id))mounted++;
      const std::string smbValue=std::to_string(mounted)+" / "+std::to_string(shares.size())+" connected";
      char compatValue[48];
      if(compatdb_loaded()) snprintf(compatValue,sizeof(compatValue),"%d titles",compatdb_count());
      else snprintf(compatValue,sizeof(compatValue),"%s","Not downloaded");
      modules_refresh();
      int installedModules=0;
      for(int i=0;i<modules_count();i++)if(modules_installed(i))installedModules++;
      const std::string moduleValue=std::to_string(installedModules)+" / "+std::to_string(modules_count())+" installed";
      const char *labels[rowCount]={"File manager","Firmware setup","SMB network shares","Download covers","Compatibility database","Homebrew modules","Library filters"};
      const char *values[rowCount]={"SD / USB / SMB",firmware_is_installed()?"Installed":"Not installed",smbValue.c_str(),"SteamGridDB",compatValue,moduleValue.c_str(),">"};
      for(int row=0;row<rowCount;row++){const std::string_view label=LauncherLocalization::Translate(labels[row]);
        const bool literalValue=row==2||row==5||(row==4&&compatdb_loaded());
        const std::string_view value=literalValue?std::string_view(values[row]):LauncherLocalization::Translate(values[row]);
        drawSettingsRowText(label.data(),value.data(),startY+row*rowHeight,columnWidth,labelX,valueX,row==sel,
        row==sel?COL_VAL:COL_TXT,row==sel?COL_VAL:COL_DIM,false,rowHeight);
      }
      FootItem footer[]={{"A","Open"},{"X","Help"},{"B","Back"}};
      drawFooterHints(footer,3,SH-26);drawFadeIn();
    };
  auto openRow=[&](){
    if(sel==0)runFileManager();
    else if(sel==1)firmwareSetupFlow();
    else if(sel==2)networkSharesScreen();
    else if(sel==3)downloadAllCovers();
    else if(sel==4)downloadCompatibilityDatabase();
    else if(sel==5)homebrewModulesScreen();
    else { libraryFilterMenu(settingsDropdownAnchor(startY+sel*rowHeight,rowHeight,drawPage)); return; }
    beginScreenFx();
  };
  beginScreenFx();
  for(;;){
    if(!beginUiFrame()){savedSelection=sel;return;}
    SDL_Event event;navRepeat();
    while(pollUiEvent(event)){
      pumpStick(event);int tx=0,ty=0;TouchKind touch=touchFeed(event,&tx,&ty);
      if(touch==TOUCH_TAP){
        if(ty<topBarH()||ty>=SH-40){savedSelection=sel;return;}
        for(int row=0;row<rowCount;row++)if(ty>=startY+row*rowHeight&&ty<startY+(row+1)*rowHeight){sel=row;openRow();break;}
        if(g_pendingInstall)return;
        continue;
      }
      if(event.type!=SDL_CONTROLLERBUTTONDOWN)continue;
      if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_UP)sel=(sel+rowCount-1)%rowCount;
      else if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_DOWN)sel=(sel+1)%rowCount;
      else if(event.cbutton.button==BTN_CONFIRM){openRow();if(g_pendingInstall)return;}
      else if(event.cbutton.button==BTN_SETTINGS){
        static const char *titles[rowCount]={"File manager","Firmware setup","SMB network shares","Download covers","Compatibility database","Homebrew modules","Library filters"};
        static const char *descriptions[rowCount]={
          "Browse every file and folder on SD, USB, and SMB. Copy, move, rename, pin folders, and install Vita PKGs, licenses, or PUP firmware from a selected file's Actions menu.",
          "Download official Vita firmware, inspect staged PUP files, or start the Vita3K firmware installer.",
          "Add, edit, connect, disconnect, and remove reusable SMB network locations for the file manager.",
          "Downloads missing covers and background artwork from SteamGridDB. Existing local artwork is preserved.",
          "Downloads the Vita3K compatibility database, which colours a small dot on each cover with that game's reported playability. The emulator reads the same file.",
          "Installs the optional modules some titles and homebrew ports expect to already be present: the SceShaccCg shader compiler, and the kubridge and FdFix plugins. Each is fetched from its own latest GitHub release.",
          "Search the library or open a collection. Favorites and recently played games have their own library tabs."};
        showHelpCard("Library & storage",titles[sel],"Storage category",descriptions[sel],nullptr,"Launcher tools");
        beginScreenFx();
      } else if(event.cbutton.button==BTN_CANCEL){savedSelection=sel;return;}
    }

    drawPage();
    presentUi();waitForNextFrame();
  }
}

static const char *settingsCategoryDescription(int screen){
  switch(screen){
    case SCR_FRAMEGEN:return "Configures LSFG 2x frame generation. Lossless.dll must be installed separately in sdmc:/config/lsfg/.";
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

// ---------------------------------------------------------------------------
// Vita users
//
// One directory per user under ux0/user/<ID>, each holding a user.xml the
// emulator parses in app::load_users. A user owns its savedata and its trophy
// tree, so switching users switches saves. The launcher owns the choice and
// emits it as config.yml's user-id, because it rewrites that file on every
// launch and would otherwise clobber whatever the emulator picked.
// ---------------------------------------------------------------------------

struct VitaUser { std::string id, name; };

static std::string userDirectory(const std::string &id){
  return std::string(USER_DIR) + "/" + id;
}

static bool g_userSummaryValid=false;
static std::string g_userSummary;
static void invalidateUserSummary(){ g_userSummaryValid=false; }

static std::vector<VitaUser> loadVitaUsers(){
  std::vector<VitaUser> users;
  DIR *dir=opendir(USER_DIR);
  if(!dir) return users;
  while(dirent *entry=readdir(dir)){
    const std::string name=entry->d_name;
    if(name.empty()||name=="."||name=="..") continue;
    const std::string path=userDirectory(name);
    struct stat info{};
    if(stat(path.c_str(),&info)!=0||!S_ISDIR(info.st_mode)) continue;

    tinyxml2::XMLDocument doc;
    if(doc.LoadFile((path+"/user.xml").c_str())!=tinyxml2::XML_SUCCESS) continue;
    const tinyxml2::XMLElement *root=doc.FirstChildElement("user");
    if(!root) continue;

    VitaUser user;
    // The directory name is the identity, not the id attribute: every path here
    // is built from it, and saveVitaUser keeps the attribute in step.
    user.id=name;
    const char *label=root->Attribute("name");
    user.name=(label&&*label)?label:user.id;
    users.push_back(std::move(user));
  }
  closedir(dir);
  std::sort(users.begin(),users.end(),[](const VitaUser &a,const VitaUser &b){return a.id<b.id;});
  return users;
}

// Matches app::next_free_id: the lowest unused two-digit id.
static std::string nextFreeUserId(const std::vector<VitaUser> &users){
  for(int candidate=0;candidate<100;candidate++){
    char id[4]; snprintf(id,sizeof(id),"%02d",candidate);
    bool taken=false;
    for(const VitaUser &user:users) if(user.id==id){taken=true;break;}
    if(!taken) return id;
  }
  return {};
}

// Rewrites only the name, so a theme or background the emulator stored survives.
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
  invalidateUserSummary();
  return true;
}

static std::string currentUserId(){ return storeGet(g_global,"Wrapper/UserId",""); }

// Recomputed only when the user set changes: runSettingsRoot draws this every
// frame, and loadVitaUsers scans a directory and parses XML off the SD card.
static std::string activeUserSummaryUncached(){
  const std::string active=currentUserId();
  const std::vector<VitaUser> users=loadVitaUsers();
  for(const VitaUser &user:users) if(user.id==active) return user.name;
  if(users.empty()) return std::string(LauncherLocalization::Translate("no users yet"));
  char summary[48];
  snprintf(summary,sizeof(summary),"%d %s",(int)users.size(),
    LauncherLocalization::Translate(users.size()==1?"user":"users").data());
  return summary;
}

static const std::string &activeUserSummary(){
  if(!g_userSummaryValid){ g_userSummary=activeUserSummaryUncached(); g_userSummaryValid=true; }
  return g_userSummary;
}

static void setCurrentUserId(const std::string &id){
  storeSet(g_global,"Wrapper/UserId",id.c_str());
  storeSave(g_global,LAUNCHER_INI);
  invalidateUserSummary();
}

// SceNpManager rejects names longer than this, which breaks trophy-using titles.
static constexpr size_t kUserNameMax=16;

static void usersScreen(){
  std::vector<VitaUser> users=loadVitaUsers();
  std::string active=currentUserId();
  // A user deleted outside the launcher must not stay selected.
  if(!active.empty()&&std::none_of(users.begin(),users.end(),
       [&](const VitaUser &user){return user.id==active;})){
    active.clear();
    setCurrentUserId("");
  }

  int sel=0;
  const int rowHeight=g_launcherPortrait?settingsRowH():64;
  const int startY=std::max(settingsListY(),topBarH()+36);

  const auto rowCount=[&]{return (int)users.size()+1;};   // + "Create a user"
  const auto refresh=[&]{
    users=loadVitaUsers();
    active=currentUserId();
    if(sel>=rowCount()) sel=rowCount()-1;
    if(sel<0) sel=0;
  };

  const auto createUser=[&]{
    char name[kUserNameMax+1];
    if(!promptText("Name for the new user","",name,sizeof(name))) return;
    const std::string id=nextFreeUserId(users);
    if(id.empty()){ toastStatic("No free user slot is available"); return; }
    if(!saveVitaUser(id,name)){ toastStatic("Could not create the user"); return; }
    if(active.empty()) setCurrentUserId(id);
    refresh();
    toastStatic("User created");
  };

  const auto userActions=[&](const VitaUser &user){
    const bool isActive=user.id==active;
    const char *titles[3]={"Use this user","Rename","Delete"};
    const char *kinds[3]={"Active profile","Profile name","Profile and its data"};
    const char *descriptions[3]={
      "Selects this user for the next game launch. Save data and trophies belong to the selected user.",
      "Changes the displayed name. Vita software rejects names longer than 16 characters.",
      "Deletes this user together with all of its save data and trophies. This cannot be undone."};
    int choice=0;
    beginScreenFx();
    for(;;){
      if(!beginUiFrame()) return;
      SDL_Event event; navRepeat();
      while(pollUiEvent(event)){
        pumpStick(event); int tx=0,ty=0; TouchKind touch=touchFeed(event,&tx,&ty);
        if(touch==TOUCH_TAP){
          if(ty<topBarH()||ty>=SH-40) return;
          for(int row=0;row<3;row++)
            if(ty>=startY+row*rowHeight&&ty<startY+(row+1)*rowHeight){
              choice=row;
              SDL_Event press{}; press.type=SDL_CONTROLLERBUTTONDOWN; press.cbutton.button=BTN_CONFIRM;
              SDL_PushEvent(&press); break;
            }
          continue;
        }
        if(event.type!=SDL_CONTROLLERBUTTONDOWN) continue;
        if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_UP) choice=(choice+2)%3;
        else if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_DOWN) choice=(choice+1)%3;
        else if(event.cbutton.button==BTN_SETTINGS){
          showHelpCard("Users",titles[choice],kinds[choice],descriptions[choice],nullptr,"User action");
          beginScreenFx();
        }
        else if(event.cbutton.button==BTN_CANCEL) return;
        else if(event.cbutton.button==BTN_CONFIRM){
          if(choice==0){
            setCurrentUserId(user.id);
            toastStatic("User selected");
            return;
          }
          if(choice==1){
            char name[kUserNameMax+1];
            if(promptText("New name",user.name.c_str(),name,sizeof(name))){
              if(saveVitaUser(user.id,name)) toastStatic("User renamed");
              else toastStatic("Could not rename the user");
            }
            return;
          }
          if(confirmBox("Delete this user?",
               {user.name+" ("+user.id+")",
                uiText("All of this user's save data and trophies are deleted."),
                uiText("Installed games and their files are not touched.")})){
            rmrf(userDirectory(user.id));
            fsdevCommitDevice("sdmc");
            invalidateUserSummary();
            if(user.id==active) setCurrentUserId("");
            toastStatic("User deleted");
          }
          return;
        }
      }
      clearUiBackground(); drawLocalizedHeader("Users",user.name.c_str());
      int columnX,columnWidth,labelX,valueX; listCol(&columnX,&columnWidth,&labelX,&valueX);
      glassPanel(columnX-12,startY-10,columnWidth+24,3*rowHeight+18);
      const int inset=g_launcherPortrait?portraitRowInset():2;
      const float target=(float)(startY+choice*rowHeight+inset);
      g_hy=(!g_uiAnimations||g_hy<0)?target:g_hy+(target-g_hy)*0.30f;
      drawRowHighlight(columnX,(int)g_hy,columnWidth,rowHeight-inset*2);
      for(int row=0;row<3;row++){
        const std::string_view label=LauncherLocalization::Translate(titles[row]);
        const char *value=row==0?(isActive?"Selected":"Not selected"):"";
        const std::string_view shown=*value?LauncherLocalization::Translate(value):std::string_view("");
        drawSettingsRowText(label.data(),shown.data(),startY+row*rowHeight,columnWidth,labelX,valueX,
          row==choice,row==choice?COL_VAL:COL_TXT,row==choice?COL_VAL:COL_DIM,false,rowHeight);
      }
      FootItem footer[]={{"A","Select"},{"X","Help"},{"B","Back"}};
      drawFooterHints(footer,3,SH-26); drawFadeIn(); presentUi(); waitForNextFrame();
    }
  };

  beginScreenFx();
  for(;;){
    if(!beginUiFrame()) return;
    int count=rowCount();
    SDL_Event event; navRepeat();
    while(pollUiEvent(event)){
      pumpStick(event); int tx=0,ty=0; TouchKind touch=touchFeed(event,&tx,&ty);
      if(touch==TOUCH_TAP){
        if(ty<topBarH()||ty>=SH-40) return;
        for(int row=0;row<count;row++)
          if(ty>=startY+row*rowHeight&&ty<startY+(row+1)*rowHeight){
            sel=row;
            SDL_Event press{}; press.type=SDL_CONTROLLERBUTTONDOWN; press.cbutton.button=BTN_CONFIRM;
            SDL_PushEvent(&press); break;
          }
        continue;
      }
      if(event.type!=SDL_CONTROLLERBUTTONDOWN) continue;
      if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_UP) sel=(sel+count-1)%count;
      else if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_DOWN) sel=(sel+1)%count;
      else if(event.cbutton.button==BTN_SETTINGS){
        showHelpCard("Users","Vita users","User profiles",
          "Each user has its own save data and trophies. The selected user is the one every game is launched as. "
          "Vita3K creates a default user the first time a game runs if none exists.",nullptr,"Launcher section");
        beginScreenFx();
      }
      else if(event.cbutton.button==BTN_CANCEL) return;
      else if(event.cbutton.button==BTN_CONFIRM){
        if(sel==(int)users.size()) createUser();
        else userActions(users[(size_t)sel]);
        refresh();
        beginScreenFx();
      }
    }

    // The handlers above can add or delete a user, so re-read the row count
    // before drawing rather than trusting the value sampled at frame start.
    count=rowCount();
    clearUiBackground(); drawLocalizedHeader("Users",nullptr);
    int columnX,columnWidth,labelX,valueX; listCol(&columnX,&columnWidth,&labelX,&valueX);
    glassPanel(columnX-12,startY-10,columnWidth+24,count*rowHeight+18);
    const int inset=g_launcherPortrait?portraitRowInset():2;
    const float target=(float)(startY+sel*rowHeight+inset);
    g_hy=(!g_uiAnimations||g_hy<0)?target:g_hy+(target-g_hy)*0.30f;
    drawRowHighlight(columnX,(int)g_hy,columnWidth,rowHeight-inset*2);
    for(int row=0;row<count;row++){
      const bool current=row==sel;
      if(row==(int)users.size()){
        const std::string_view label=LauncherLocalization::Translate("Create a user");
        drawSettingsRowText(label.data(),"+",startY+row*rowHeight,columnWidth,labelX,valueX,
          current,current?COL_VAL:COL_TXT,current?COL_VAL:COL_DIM,false,rowHeight);
        continue;
      }
      const VitaUser &user=users[(size_t)row];
      const std::string_view value=user.id==active
        ? LauncherLocalization::Translate("Selected")
        : std::string_view(user.id);
      drawSettingsRowText(user.name.c_str(),value.data(),startY+row*rowHeight,columnWidth,labelX,valueX,
        current,current?COL_VAL:COL_TXT,current?COL_VAL:COL_DIM,false,rowHeight);
    }
    if(users.empty())
      drawTextC(g_font_sm,SW/2,startY+count*rowHeight+26,
        LauncherLocalization::Translate("Vita3K creates a default user on first launch").data(),COL_DIM);
    FootItem footer[]={{"A","Open"},{"X","Help"},{"B","Back"}};
    drawFooterHints(footer,3,SH-26); drawFadeIn(); presentUi(); waitForNextFrame();
  }
}

static void runSettingsRoot(SDL_GameController *pad,const char *ctx){
  static const int emulatorOrder[]={SCR_EMULATION,SCR_GRAPHICS,SCR_AUDIO,SCR_SYSTEM,SCR_NETWORK,SCR_CONTROLLER};
  const bool global=!(ctx&&*ctx);
  constexpr int launcherRows=4;
  const int emulatorCount=(int)(sizeof(emulatorOrder)/sizeof(*emulatorOrder));
  const int count=global?launcherRows+emulatorCount:1+emulatorCount;
  int rowHeight=0,startY=0,sectionGap=0;
  const auto layout=[&](){rowHeight=settingsRowH();startY=settingsListY()+40;sectionGap=global?56:0;};
  layout();
  int sel=0;
  auto rowY=[&](int index){return startY+index*rowHeight+(global&&index>=launcherRows?sectionGap:0);};
  beginScreenFx();
  for(;;){
    if(!beginUiFrame())return;
    layout();
    SDL_Event event;navRepeat();
    while(pollUiEvent(event)){
      pumpStick(event);int tx=0,ty=0;TouchKind touch=touchFeed(event,&tx,&ty);
      if(touch==TOUCH_TAP){
        if(ty<topBarH()||ty>=SH-40)return;
        for(int row=0;row<count;row++)if(ty>=rowY(row)&&ty<rowY(row)+rowHeight){
          sel=row;SDL_Event press{};press.type=SDL_CONTROLLERBUTTONDOWN;press.cbutton.button=BTN_CONFIRM;SDL_PushEvent(&press);break;
        }
        continue;
      }
      if(event.type!=SDL_CONTROLLERBUTTONDOWN)continue;
      if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_UP)sel=(sel+count-1)%count;
      else if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_DOWN)sel=(sel+1)%count;
      else if(event.cbutton.button==BTN_CONFIRM){
        if(global&&sel==0){launcherSettingsScreen();if(g_updateInstallExitRequested)return;}
        else if(global&&sel==1){libraryStorageScreen();if(g_pendingInstall)return;}
        else if(global&&sel==2)usersScreen();
        else if(global&&sel==3)runSettings(SCR_FRAMEGEN,pad,ctx);
        else {
          const int offset=global?sel-launcherRows:sel-1;
          const int screen=!global&&sel==0?SCR_FRAMEGEN:emulatorOrder[offset];
          runSettings(screen,pad,ctx);
        }
        beginScreenFx();
      } else if(event.cbutton.button==BTN_SETTINGS){
        if(global&&sel==0)showHelpCard("Settings","Launcher","Launcher settings","Appearance, rotation, library grid, animations, sounds, artwork downloads, and launcher updates.",nullptr,"Launcher section");
        else if(global&&sel==1)showHelpCard("Settings","Library & storage","Storage tools","Full SD, USB, and SMB file management, Vita content installation, firmware setup, and network-share management.",nullptr,"Launcher section");
        else if(global&&sel==2)showHelpCard("Settings","Users","User profiles","Creates, renames, deletes, and selects Vita users. Each user owns its own save data and trophies.",nullptr,"Launcher section");
        else {
          const int offset=global?sel-launcherRows:sel-1;
          const int screen=(global&&sel==3)||(!global&&sel==0)?SCR_FRAMEGEN:emulatorOrder[offset];
          showHelpCard(global?"Settings":"Per-game settings",g_screens[screen].title,"Vita3K setting category",settingsCategoryDescription(screen),nullptr,global?"Global emulator settings":"Game override");
        }
        beginScreenFx();
      } else if(event.cbutton.button==BTN_CANCEL)return;
    }

    layout();
    clearUiBackground();drawLocalizedHeader(global?"Settings":"Per-game settings",global?uiText("Global settings").c_str():ctx);
    int columnX,columnWidth,labelX,valueX;listCol(&columnX,&columnWidth,&labelX,&valueX);
    if(global){
      drawSectionHeading("General",columnX,startY-44,columnWidth);
      glassPanel(columnX-12,startY-8,columnWidth+24,launcherRows*rowHeight+16);
      const int emulatorY=rowY(launcherRows);
      drawSectionHeading("Emulator",columnX,emulatorY-44,columnWidth);
      glassPanel(columnX-12,emulatorY-8,columnWidth+24,emulatorCount*rowHeight+16);
    }else{
      drawSectionHeading("Emulator",columnX,startY-44,columnWidth);
      glassPanel(columnX-12,startY-8,columnWidth+24,count*rowHeight+16);
    }
    const int inset=g_launcherPortrait?portraitRowInset():2;
    float target=(float)(rowY(sel)+inset);
    g_hy=(!g_uiAnimations||g_hy<0)?target:g_hy+(target-g_hy)*0.30f;
    drawRowHighlight(columnX,(int)g_hy,columnWidth,rowHeight-inset*2);
    for(int index=0;index<count;index++){
      const int slot=rowY(index);const bool current=index==sel;
      if(global&&index==0){
        const char *theme=storeGet(g_global,"Wrapper/Theme","xmb");
        const char *value=!strcmp(theme,"classic")?"Classic":"XMB (PS3)";
        const std::string_view label=LauncherLocalization::Translate("Launcher");
        drawSettingsRowText(label.data(),value,slot,columnWidth,labelX,valueX,current,current?COL_VAL:COL_TXT,current?COL_VAL:COL_DIM,false,rowHeight);
      } else if(global&&index==1){
        const std::string_view label=LauncherLocalization::Translate("Library & storage");
        drawSettingsRowText(label.data(),"files / firmware / network",slot,columnWidth,labelX,valueX,current,current?COL_VAL:COL_TXT,current?COL_VAL:COL_DIM,false,rowHeight);
      } else if(global&&index==2){
        const std::string_view label=LauncherLocalization::Translate("Users");
        const std::string &userValue=activeUserSummary();
        drawSettingsRowText(label.data(),userValue.c_str(),slot,columnWidth,labelX,valueX,current,current?COL_VAL:COL_TXT,current?COL_VAL:COL_DIM,false,rowHeight);
      } else {
        const int offset=global?index-launcherRows:index-1;
        const int screen=(global&&index==3)||(!global&&index==0)?SCR_FRAMEGEN:emulatorOrder[offset];
        const char *value=">";
        std::string frameValue;
        if(screen==SCR_FRAMEGEN){frameValue=!lsfgDllInstalled()?"Lossless.dll missing":(!strcmp(iniGet("switch-lsfg-enabled","false"),"true")?"LSFG 2x enabled":"Off");value=frameValue.c_str();}
        const std::string_view label=LauncherLocalization::Translate(g_screens[screen].title);
        drawSettingsRowText(label.data(),value,slot,columnWidth,labelX,valueX,current,current?COL_VAL:COL_TXT,current?COL_VAL:COL_DIM,false,rowHeight);
      }
    }
    FootItem footer[]={{"A","Open"},{"X","Help"},{"B","Back"}};
    drawFooterHints(footer,3,SH-26);drawFadeIn();presentUi();waitForNextFrame();
  }
}
static std::vector<std::string> wrapTextLines(TTF_Font *font,const std::string &text,int maxWidth){
  std::vector<std::string> output;
  if(text.empty()){output.emplace_back();return output;}
  std::string current;
  size_t position=0;
  while(position<text.size()){
    while(position<text.size()&&text[position]==' ')position++;
    size_t end=text.find(' ',position);
    std::string word=text.substr(position,end==std::string::npos?std::string::npos:end-position);
    if(word.empty())break;
    std::string candidate=current.empty()?word:current+" "+word;
    if(!current.empty()&&textW(font,candidate.c_str())>maxWidth){output.push_back(current);current=word;}
    else current=std::move(candidate);
    if(end==std::string::npos)break;
    position=end+1;
  }
  if(!current.empty())output.push_back(current);
  if(output.empty())output.emplace_back();
  for(std::string &line:output)if(textW(font,line.c_str())>maxWidth)line=fittedText(font,line,maxWidth);
  return output;
}

static std::vector<std::string> wrapDialogLines(TTF_Font *font,const std::vector<std::string> &lines,int maxWidth){
  std::vector<std::string> output;
  for(const std::string &line:lines){
    auto wrapped=wrapTextLines(font,line,maxWidth);
    output.insert(output.end(),wrapped.begin(),wrapped.end());
  }
  return output;
}

static void drawToastOverlay(){
  if(g_toastMessage.empty())return;
  if(SDL_TICKS_PASSED(SDL_GetTicks(),g_toastUntil)){g_toastMessage.clear();return;}
  const int width=std::min(SW-64,std::max(240,textW(g_font_sm,g_toastMessage.c_str())+56));
  const int height=64,x=(SW-width)/2,y=SH-160;
  roundedPanel(x,y,width,height,COL_PANEL,COL_SEL,12);
  drawTextC(g_font_sm,SW/2,y+(height-fontHeight(g_font_sm))/2,fittedText(g_font_sm,g_toastMessage,width-40).c_str(),COL_TXT);
}

static void toast(const char *msg) {
  g_toastMessage=msg?msg:"";
  g_toastUntil=SDL_GetTicks()+1800;
  // Present over the current frame immediately; subsequent screen renders keep
  // the overlay visible until its timer expires without blocking input or work.
  presentUi();
}
static void toastStatic(const char *msg){
  const std::string_view shown=LauncherLocalization::Translate(msg?msg:"");
  toast(shown.data());
}

static void modalMessageRaw(const char *title, const std::vector<std::string> &lines) {
  const int pw=std::min(SW-32,g_launcherPortrait?SW-40:SW*3/4);
  TTF_Font *bodyFont=g_font;
  std::vector<std::string> wrapped=wrapDialogLines(bodyFont,lines,pw-56);
  int lineStep=fontHeight(bodyFont)+12;
  if(150+(int)wrapped.size()*lineStep>SH-32){
    bodyFont=g_font_sm;wrapped=wrapDialogLines(bodyFont,lines,pw-56);lineStep=fontHeight(bodyFont)+10;
  }
  for (;;) {
    if (!beginUiFrame()) return;
    SDL_Event e;
    navRepeat();
    while (pollUiEvent(e)) {
      pumpStick(e);
      { int tx=0,ty=0; if(touchFeed(e,&tx,&ty)==TOUCH_TAP) return; }
      if (e.type == SDL_CONTROLLERBUTTONDOWN &&
          (e.cbutton.button == BTN_CONFIRM || e.cbutton.button == BTN_CANCEL)) return;
    }
    clearUiBackground();
    int ph=std::min(SH-32,150+(int)wrapped.size()*lineStep),px=(SW-pw)/2,py=(SH-ph)/2;
    glassPanel(px,py,pw,ph);
    std::string shownTitle=fittedText(g_font_big,title?title:"",pw-48);
    drawText(g_font_big,px+28,py+22,shownTitle.c_str(),COL_TXT);
    fillRect(px+28,py+72,pw-56,1,(SDL_Color){255,255,255,24});
    int y=py+88;
    SDL_Rect clip={px+18,y-4,pw-36,std::max(1,py+ph-58-y)};SDL_RenderSetClipRect(g_ren,&clip);
    for(const std::string &line:wrapped){drawTextC(bodyFont,SW/2,y,line.c_str(),COL_TXT);y+=lineStep;}
    SDL_RenderSetClipRect(g_ren,nullptr);
    FootItem footer[]={{"A","Continue"}};
    drawFooterHints(footer,1,py+ph-30);
    presentUi(); waitForNextFrame();
  }
}

static void modalMessage(const char *title,const std::vector<std::string> &lines){
  const std::string_view shown=LauncherLocalization::Translate(title?title:"");
  modalMessageRaw(shown.data(),lines);
}

static std::string uiText(const char *text){
  return std::string(LauncherLocalization::Translate(text?text:""));
}

static void modalMessageStatic(const char *title,std::initializer_list<const char*> lines){
  std::vector<std::string> translated;translated.reserve(lines.size());
  for(const char *line:lines)translated.emplace_back(uiText(line));
  modalMessage(title,translated);
}

static bool confirmBoxRaw(const char *title, const std::vector<std::string> &lines) {
  int pw=std::min(SW-32,g_launcherPortrait?SW-40:SW*3/4);
  TTF_Font *bodyFont=g_font;
  std::vector<std::string> wrapped=wrapDialogLines(bodyFont,lines,pw-56);
  int lineStep=fontHeight(bodyFont)+12;
  if(200+(int)wrapped.size()*lineStep>SH-32){bodyFont=g_font_sm;wrapped=wrapDialogLines(bodyFont,lines,pw-56);lineStep=fontHeight(bodyFont)+10;}
  int ph=std::min(SH-32,190+(int)wrapped.size()*lineStep),px=(SW-pw)/2,py=(SH-ph)/2;
  int bw=std::min(210,(pw-54)/2),bh=56,bby=py+ph-bh-22,yesx=SW/2-bw-12,nox=SW/2+12;
  for(;;){
    if (!beginUiFrame()) return false;
    SDL_Event e;
    navRepeat();
    while(pollUiEvent(e)){
      pumpStick(e);
      { int tx=0,ty=0; if(touchFeed(e,&tx,&ty)==TOUCH_TAP && ty>=bby && ty<bby+bh){
          if(tx>=yesx && tx<yesx+bw) return true;
          if(tx>=nox  && tx<nox+bw)  return false;
      } }
      if(e.type==SDL_QUIT) return false;
      if(e.type==SDL_CONTROLLERBUTTONDOWN){
        if(e.cbutton.button==BTN_CONFIRM) return true;
        if(e.cbutton.button==BTN_CANCEL) return false;
      }
    }
    clearUiBackground();
    glassPanel(px,py,pw,ph);
    std::string shownTitle=fittedText(g_font_big,title?title:"",pw-48);
    drawText(g_font_big,px+28,py+22,shownTitle.c_str(),(SDL_Color){238,135,135,255});
    fillRect(px+28,py+72,pw-56,1,(SDL_Color){255,255,255,24});
    int y=py+88;SDL_Rect clip={px+18,y-4,pw-36,std::max(1,bby-y-10)};SDL_RenderSetClipRect(g_ren,&clip);
    for(const std::string &line:wrapped){drawTextC(bodyFont,SW/2,y,line.c_str(),COL_TXT);y+=lineStep;}
    SDL_RenderSetClipRect(g_ren,nullptr);
    const auto drawChoice=[&](int x,SDL_Texture *glyph,const char *label){
      const std::string_view shown=LauncherLocalization::Translate(label);
      int gw=0,gh=0;if(glyph)SDL_QueryTexture(glyph,nullptr,nullptr,&gw,&gh);gw/=GLYPH_SS;gh/=GLYPH_SS;
      const int textWidth=textW(g_font,shown.data()),left=x+(bw-gw-8-textWidth)/2;
      if(glyph){SDL_Rect icon={left,bby+(bh-gh)/2,gw,gh};SDL_RenderCopy(g_ren,glyph,nullptr,&icon);}
      drawText(g_font,left+gw+8,bby+(bh-fontHeight(g_font))/2,shown.data(),COL_TXT);
    };
    roundedRect(yesx,bby,bw,bh,5,(SDL_Color){115,44,51,255});
    drawChoice(yesx,g_gA,"Yes");
    roundedRect(nox,bby,bw,bh,5,COL_FOCUS);
    drawChoice(nox,g_gB,"No");
    presentUi(); waitForNextFrame();
  }
}
static bool confirmBox(const char *title,const std::vector<std::string> &lines){
  const std::string_view shown=LauncherLocalization::Translate(title?title:"");
  return confirmBoxRaw(shown.data(),lines);
}

static bool confirmBoxStatic(const char *title,std::initializer_list<const char*> lines){
  std::vector<std::string> translated;translated.reserve(lines.size());
  for(const char *line:lines)translated.emplace_back(uiText(line));
  return confirmBox(title,translated);
}

#ifndef __SWITCH2__
static void vistaOffer(){
  SDL_Texture *logo=IMG_LoadTexture(g_ren,"romfs:/vista.png");
  const int pw=std::min(SW-32,g_launcherPortrait?SW-40:780);
  const int logoSize=120,textX=28+logoSize+24,textWidth=pw-textX-28;
  const std::vector<std::string> paragraphs[]={
    wrapTextLines(g_font_sm,uiText("Vista runs Vita games natively instead of translating their code, so they run faster."),textWidth),
    wrapTextLines(g_font_sm,uiText("It needs Xenosphere for your Atmosphère version, and can move your games over on its first start."),textWidth)};
  const int lineStep=fontHeight(g_font_sm)+8,headerH=fontHeight(g_font_big)+12;
  const int bodyH=std::max(logoSize,headerH+(int)(paragraphs[0].size()+paragraphs[1].size())*lineStep+8);
  const int bw=std::min(230,(pw-54)/2),bh=56,ph=std::min(SH-32,28+bodyH+24+bh+24);
  const int px=(SW-pw)/2,py=(SH-ph)/2,bby=py+ph-bh-24,getx=SW/2-bw-12,laterx=SW/2+12;
  LauncherTransfer transfer;
  std::atomic_bool done{false};
  std::thread worker;
  std::string error;
  bool downloading=false,ok=false;
  const auto drawChoice=[&](int x,SDL_Texture *glyph,const char *label,SDL_Color face){
    roundedRect(x,bby,bw,bh,5,face);
    const std::string shown=uiText(label);
    int gw=0,gh=0;if(glyph)SDL_QueryTexture(glyph,nullptr,nullptr,&gw,&gh);gw/=GLYPH_SS;gh/=GLYPH_SS;
    const int left=x+(bw-gw-8-textW(g_font,shown.c_str()))/2;
    if(glyph){SDL_Rect icon={left,bby+(bh-gh)/2,gw,gh};SDL_RenderCopy(g_ren,glyph,nullptr,&icon);}
    drawText(g_font,left+gw+8,bby+(bh-fontHeight(g_font))/2,shown.c_str(),COL_TXT);
  };
  for(;;){
    if(!beginUiFrame()){transfer.cancel=true;break;}
    SDL_Event e;
    navRepeat();
    bool start=false,close=false;
    while(pollUiEvent(e)){
      pumpStick(e);
      { int tx=0,ty=0; if(touchFeed(e,&tx,&ty)==TOUCH_TAP&&ty>=bby&&ty<bby+bh){
          if(!downloading&&tx>=getx&&tx<getx+bw) start=true;
          else if(tx>=(downloading?SW/2-bw/2:laterx)&&tx<(downloading?SW/2-bw/2:laterx)+bw) close=true;
      } }
      if(e.type==SDL_QUIT) close=true;
      if(e.type==SDL_CONTROLLERBUTTONDOWN){
        if(e.cbutton.button==BTN_CONFIRM&&!downloading) start=true;
        if(e.cbutton.button==BTN_CANCEL) close=true;
      }
    }
    if(start&&!g_networkReady){
      modalMessageStatic("No connection",{"Connect the Switch to the internet to download Vista."});
      continue;
    }
    if(start){
      downloading=true;
      worker=std::thread([&]{ok=LauncherUpdate_DownloadVista(transfer,error);done=true;});
    }
    if(close){
      if(!downloading) break;
      transfer.cancel=true;
    }
    if(downloading&&done) break;

    clearUiBackground();
    glassPanel(px,py,pw,ph);
    if(logo){SDL_Rect icon={px+28,py+28,logoSize,logoSize};SDL_RenderCopy(g_ren,logo,nullptr,&icon);}
    const int left=px+textX;
    int y=py+26;
    drawText(g_font_big,left,y,"Vista",COL_TXT);
    y+=fontHeight(g_font_big)+12;
    if(!downloading){
      for(const auto &paragraph:paragraphs){
        for(const std::string &line:paragraph){drawText(g_font_sm,left,y,line.c_str(),COL_TXT);y+=lineStep;}
        y+=8;
      }
      drawChoice(getx,g_gA,"Download",(SDL_Color){24,96,140,255});
      drawChoice(laterx,g_gB,"Not now",COL_FOCUS);
    } else {
      const std::uint64_t got=transfer.downloaded,total=transfer.total;
      char status[96];
      if(transfer.cancel) snprintf(status,sizeof(status),"%s",uiText("Cancelling...").c_str());
      else if(total) snprintf(status,sizeof(status),"%s %.1f / %.1f MB",uiText("Downloading Vista").c_str(),got/1048576.0,total/1048576.0);
      else snprintf(status,sizeof(status),"%s",uiText("Connecting...").c_str());
      drawText(g_font_sm,left,y,status,COL_TXT);
      drawProgressBar(left,y+lineStep+6,textWidth,12,total?(double)got/total:0.0);
      drawChoice(SW/2-bw/2,g_gB,"Cancel",COL_FOCUS);
    }
    presentUi();waitForNextFrame();
  }
  if(worker.joinable()) worker.join();
  if(logo) SDL_DestroyTexture(logo);
  if(!downloading) return;
  if(ok)
    modalMessageStatic("Vista downloaded",{"Saved to sdmc:/switch/vista/vista.nro.",
      "Install Xenosphere (aks796.github.io/xenosphere), then start Vista from a HOME menu icon."});
  else if(!transfer.cancel)
    modalMessage("Download failed",{error});
}
#endif

static std::string installedReleaseTag(){
  const std::string built=LauncherUpdate_BuiltReleaseTag();
  const std::string stored=trim(storeGet(g_global,INSTALLED_RELEASE_TAG_KEY,""));
  if(stored.empty()||LauncherUpdate_IsNewer(built,stored))return built;
  return stored;
}

static std::string launcherUpdateStatusText(){
  LauncherUpdateSnapshot snapshot=LauncherUpdate_GetSnapshot();
  switch(snapshot.state){
    case LauncherUpdateState::Checking:return "Checking...";
    case LauncherUpdateState::UpdateAvailable:return "Version "+snapshot.release.tag+" available";
    case LauncherUpdateState::UpToDate:return "Up to date";
    case LauncherUpdateState::Downloading:return "Downloading...";
    case LauncherUpdateState::ReadyToInstall:return "Ready to install";
    case LauncherUpdateState::Installing:return "Installing...";
    case LauncherUpdateState::Installed:return "Installed";
    case LauncherUpdateState::Cancelled:return "Cancelled";
    case LauncherUpdateState::Error:return "Check failed";
    default:return "Installed "+installedReleaseTag();
  }
}

static std::vector<std::string> wrapReleaseNotes(const std::string &notes,int maxWidth){
  std::vector<std::string> output;
  size_t start=0;
  while(start<=notes.size()){
    size_t end=notes.find('\n',start);
    std::string line=trim(notes.substr(start,end==std::string::npos?std::string::npos:end-start));
    if(line.empty())output.emplace_back();
    else {
      auto wrapped=wrapTextLines(g_font_sm,line,maxWidth);
      output.insert(output.end(),wrapped.begin(),wrapped.end());
    }
    if(end==std::string::npos)break;
    start=end+1;
  }
  if(output.empty())output.push_back("No release notes were provided.");
  return output;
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
  beginScreenFx();
  for(;;){
    if(!beginUiFrame())return;
    SDL_Event event;navRepeat();
    while(pollUiEvent(event)){
      pumpStick(event);
      int tx=0,ty=0;TouchKind touch=touchFeed(event,&tx,&ty);
      if(touch==TOUCH_TAP&&ty>=SH-92){
        SDL_Event press{};press.type=SDL_CONTROLLERBUTTONDOWN;
        press.cbutton.button=tx<SW/2?BTN_CONFIRM:BTN_CANCEL;SDL_PushEvent(&press);continue;
      }
      if(event.type!=SDL_CONTROLLERBUTTONDOWN)continue;
      LauncherUpdateSnapshot snapshot=LauncherUpdate_GetSnapshot();
      if(event.cbutton.button==BTN_CANCEL){
        if(snapshot.state==LauncherUpdateState::Checking||snapshot.state==LauncherUpdateState::Downloading)
          LauncherUpdate_Cancel();
        return;
      }
      if(event.cbutton.button!=BTN_CONFIRM)continue;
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
      beginScreenFx();
    }

    LauncherUpdateSnapshot snapshot=LauncherUpdate_GetSnapshot();
    clearUiBackground();drawLocalizedHeader("Vita3K-nx Update",nullptr);
    int panelX=g_launcherPortrait?24:std::max(48,SW/10),panelW=SW-panelX*2;
    int panelY=topBarH()+(g_launcherPortrait?24:32),panelH=SH-panelY-(g_launcherPortrait?116:86);
    glassPanel(panelX,panelY,panelW,panelH);
    std::string status,detail;
    switch(snapshot.state){
      case LauncherUpdateState::Idle:status="Ready to check for updates";break;
      case LauncherUpdateState::Checking:status="Checking GitHub releases...";break;
      case LauncherUpdateState::UpdateAvailable:
        status="Version "+snapshot.release.tag+" is available";
        detail="Installed: "+installedReleaseTag()+"    Asset: "+snapshot.release.assetName;break;
      case LauncherUpdateState::UpToDate:
        status="You are up to date";detail="Installed: "+installedReleaseTag();break;
      case LauncherUpdateState::Downloading:{
        status="Downloading "+snapshot.release.assetName;
        char progress[128];
        if(snapshot.total)snprintf(progress,sizeof(progress),"%.1f / %.1f MiB    %llu%%",
          snapshot.downloaded/1048576.0,snapshot.total/1048576.0,
          (unsigned long long)std::min<std::uint64_t>(100,snapshot.downloaded*100/snapshot.total));
        else snprintf(progress,sizeof(progress),"%.1f MiB",snapshot.downloaded/1048576.0);
        detail=progress;break;
      }
      case LauncherUpdateState::ReadyToInstall:status="Download verified";break;
      case LauncherUpdateState::Installing:status="Installing update...";break;
      case LauncherUpdateState::Installed:status="Update installed";break;
      case LauncherUpdateState::Cancelled:status="Update cancelled";break;
      case LauncherUpdateState::Error:status="Update failed";detail=snapshot.error;break;
    }
    std::string shownStatus=fittedText(g_font_big,status,panelW-64);
    drawTextC(g_font_big,SW/2,panelY+28,shownStatus.c_str(),COL_VAL);
    if(!detail.empty()){
      auto details=wrapTextLines(g_font_sm,detail,panelW-64);int y=panelY+92;
      for(const std::string &line:details){drawTextC(g_font_sm,SW/2,y,line.c_str(),snapshot.state==LauncherUpdateState::Error?(SDL_Color){245,130,120,255}:COL_DIM);y+=fontHeight(g_font_sm)+7;}
    }
    if(snapshot.state==LauncherUpdateState::Downloading&&snapshot.total){
      int barX=panelX+32,barY=panelY+150,barW=panelW-64;
      drawProgressBar(barX,barY,barW,14,(double)snapshot.downloaded/snapshot.total);
    }
    if(!snapshot.release.notes.empty()){
      int notesY=panelY+(snapshot.state==LauncherUpdateState::Downloading?190:150);
      drawText(g_font,panelX+32,notesY,"Release notes",COL_HI);
      notesY+=fontHeight(g_font)+12;
      auto notes=wrapReleaseNotes(snapshot.release.notes,panelW-64);
      SDL_Rect clip={panelX+28,notesY-4,panelW-56,std::max(1,panelY+panelH-notesY-18)};
      SDL_RenderSetClipRect(g_ren,&clip);
      int maxLines=std::max(1,clip.h/(fontHeight(g_font_sm)+7));
      for(int i=0;i<(int)notes.size()&&i<maxLines;i++){
        drawText(g_font_sm,panelX+32,notesY+i*(fontHeight(g_font_sm)+7),notes[i].c_str(),COL_TXT);
      }
      SDL_RenderSetClipRect(g_ren,nullptr);
    }
    if(snapshot.state==LauncherUpdateState::UpdateAvailable){FootItem foot[]={{"A","Download"},{"B","Back"}};drawFooterHints(foot,2,SH-26);}
    else if(snapshot.state==LauncherUpdateState::ReadyToInstall){FootItem foot[]={{"A","Install & Exit"},{"B","Back"}};drawFooterHints(foot,2,SH-26);}
    else if(snapshot.state==LauncherUpdateState::Error||snapshot.state==LauncherUpdateState::Cancelled||snapshot.state==LauncherUpdateState::UpToDate){FootItem foot[]={{"A","Check Again"},{"B","Back"}};drawFooterHints(foot,2,SH-26);}
    else {FootItem foot[]={{"B",(snapshot.state==LauncherUpdateState::Checking||snapshot.state==LauncherUpdateState::Downloading)?"Cancel":"Back"}};drawFooterHints(foot,1,SH-26);}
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
  const auto footer=libraryFooter();
  const int reserve=measureFooter(footer.data(),(int)footer.size()).height;
  const int width=std::min(540,SW-40),height=92,x=SW-width-24,y=SH-reserve-height-12;
  roundedPanel(x,y,width,height,COL_CARD,COL_SEL);
  const std::string title="Vita3K-nx "+g_updateNoticeTag+" is available";
  drawText(g_font,x+22,y+16,fittedText(g_font,title,width-44).c_str(),COL_VAL);
  drawText(g_font_sm,x+22,y+54,LauncherLocalization::Translate("Settings > Launcher > Check for Updates").data(),COL_TXT);
}

static const char *gridDbErrorText(int result) {
  if(result==GRIDDB_NO_KEY) return "The SteamGridDB API key was rejected.";
  if(result==GRIDDB_NO_NET) return "Could not connect to SteamGridDB.";
  if(result==GRIDDB_NOT_FOUND) return "No matching artwork was found.";
  return "SteamGridDB returned an unexpected error.";
}

static bool runCancellableNetworkTask(const char *title,const std::string &detail,
                                      const std::function<void(const std::atomic_bool&)> &task){
  std::atomic_bool cancel{false},complete{false};
  std::thread worker([&]{task(cancel);complete.store(true,std::memory_order_release);
    SDL_Event wake{};wake.type=USB_STATUS_EVENT;SDL_PushEvent(&wake);});
  beginScreenFx();
  while(!complete.load(std::memory_order_acquire)){
    if(!beginUiFrame()){cancel.store(true,std::memory_order_release);break;}
    SDL_Event event;while(pollUiEvent(event)){pumpStick(event);int x=0,y=0;const TouchKind touch=touchFeed(event,&x,&y);
      if((event.type==SDL_CONTROLLERBUTTONDOWN&&event.cbutton.button==BTN_CANCEL)||
         (touch==TOUCH_TAP&&y>=SH-80))cancel.store(true,std::memory_order_release);}
    clearUiBackground();drawLocalizedHeader(title,nullptr);
    const int panelWidth=std::min(940,SW-64),lineHeight=fontHeight(g_font)+8;
    const auto lines=wrapTextLines(g_font,detail,panelWidth-64);
    const int panelHeight=std::max(140,(int)lines.size()*lineHeight+64);
    glassPanel((SW-panelWidth)/2,(SH-panelHeight)/2,panelWidth,panelHeight);
    int y=(SH-(int)lines.size()*lineHeight)/2;
    for(const std::string &line:lines){drawTextC(g_font,SW/2,y,line.c_str(),COL_TXT);y+=fontHeight(g_font)+8;}
    FootItem footer[]={{"B","Cancel"}};drawFooterHints(footer,1,SH-26);
    drawFadeIn();presentUi();waitForNextFrame();
  }
  if(worker.joinable())worker.join();
  return !cancel.load(std::memory_order_acquire);
}

struct GameDetailLayout { SDL_Rect preview,content; };
static GameDetailLayout gameDetailLayout(){
  const int top=topBarH()+24,bottom=SH-settingsFooterReserve()-12;
  if(g_launcherPortrait){
    const int height=270,width=height*2/3;
    return {{(SW-width)/2,top,width,height},{32,top+height+32,SW-64,bottom-top-height-32}};
  }
  const int width=260,height=width*3/2;
  return {{56,top+std::max(0,(bottom-top-height)/2),width,height},{360,top,SW-416,bottom-top}};
}
static void drawArtworkPreview(SDL_Texture *texture,const SDL_Rect &rect,bool selected=false){
  if(selected) roundedPanel(rect.x-10,rect.y-10,rect.w+20,rect.h+20,COL_PANEL,COL_SEL);
  else glassPanel(rect.x-10,rect.y-10,rect.w+20,rect.h+20);
  fillRect(rect.x,rect.y,rect.w,rect.h,COL_CARD);
  if(texture){
    SDL_SetTextureAlphaMod(texture,255); SDL_SetTextureColorMod(texture,255,255,255);
    int w=0,h=0;SDL_QueryTexture(texture,nullptr,nullptr,&w,&h);
    const SDL_Rect fitted=fitArtworkRect(w,h,rect);
    SDL_RenderCopy(g_ren,texture,nullptr,&fitted);
  } else {
    drawTextC(g_font_sm,rect.x+rect.w/2,rect.y+(rect.h-fontHeight(g_font_sm))/2,
              tr("NO COVER"),COL_DIM);
  }
}
static void drawGamePreview(Game &game,const SDL_Rect &rect){
  g_cover_budget=1;ensureCover(game);
  drawArtworkPreview(game.cover,rect);
}

static GameDetailLayout artworkPickerLayout(bool background){
  if(!background)return gameDetailLayout();
  const int top=topBarH()+24,bottom=SH-settingsFooterReserve()-12;
  if(g_launcherPortrait){
    const int width=SW-80,height=width*9/16;
    return {{40,top,width,height},{40,top+height+60,width,std::max(80,bottom-top-height-60)}};
  }
  const int width=680,height=width*9/16;
  return {{40,top+(bottom-top-height)/2,width,height},{768,top,SW-824,bottom-top}};
}

static void drawArtworkPicker(const std::vector<GridDbArtwork> &artworks,const char *gameName,
                              bool background,int sel,int top,SDL_Texture *preview,bool previewFailed){
  const GameDetailLayout layout=artworkPickerLayout(background);
  const int rowHeight=settingsRowH()+8,listX=layout.content.x,listWidth=layout.content.w;
  const int startY=layout.content.y+44,visible=std::max(1,(layout.content.h-52)/rowHeight);
  clearUiBackground(); drawHeader(tr(background?"Choose background artwork":"Choose cover artwork"),gameName);
  drawSectionHeading("Online artwork",listX,startY-44,listWidth);
  glassPanel(listX-8,startY-8,listWidth+16,std::min(visible,(int)artworks.size())*rowHeight+16);
  for(int row=0;row<visible&&top+row<(int)artworks.size();row++){
    int index=top+row,itemY=startY+row*rowHeight,textY=itemY+(rowHeight-fontHeight(g_font))/2; bool current=index==sel;
    if(current) drawRowHighlight(listX,itemY,listWidth,rowHeight-3);
    std::string label=uiText("Artwork")+" "+std::to_string(index+1);
    drawText(g_font,listX+26,textY,label.c_str(),current?COL_VAL:COL_TXT);
    if(artworks[index].width>0&&artworks[index].height>0){
      std::string dimensions=std::to_string(artworks[index].width)+"x"+std::to_string(artworks[index].height);
      drawTextR(g_font_sm,listX+listWidth-20,textY+(fontHeight(g_font)-fontHeight(g_font_sm))/2,dimensions.c_str(),current?COL_VAL:COL_DIM);
    }
  }
  drawArtworkPreview(preview,layout.preview,preview!=nullptr);
  if(previewFailed){
    const SDL_Rect &rect=layout.preview;
    fillRect(rect.x,rect.y,rect.w,rect.h,COL_CARD);
    drawWrapped(g_font_sm,rect.x+16,rect.y+rect.h/2-30,rect.w-32,fontHeight(g_font_sm)+6,3,
          tr("Preview unavailable"),COL_DIM);
  }
  FootItem footer[]={{"A","Use artwork"},{"B",background?"Skip background":"Back"}};
  drawFooterHints(footer,2,SH-26);
}

static int chooseCoverArtwork(const std::vector<GridDbArtwork> &artworks,const char *gameName,bool background=false) {
  if(artworks.empty()) return -1;
  const GameDetailLayout layout=artworkPickerLayout(background);
  const int rowHeight=settingsRowH()+8,listX=layout.content.x,listWidth=layout.content.w;
  const int startY=layout.content.y+44;
  const int visible=std::max(1,(layout.content.h-52)/rowHeight);
  const int previewWidth=layout.preview.w,previewHeight=layout.preview.h;
  const std::string temporary=std::string(COVERS_DIR)+"/.sgdb-preview.img";
  int sel=0,top=0,loaded=-1;
  SDL_Texture *preview=nullptr;
  bool previewFailed=false;
  auto releasePreview=[&](){ if(preview) SDL_DestroyTexture(preview); preview=nullptr; remove(temporary.c_str()); };
  auto loadPreview=[&](int index){
    releasePreview(); loaded=index; previewFailed=false;
    const std::string &url=artworks[index].thumbnailUrl.empty()?artworks[index].url:artworks[index].thumbnailUrl;
    int result=GRIDDB_CANCELLED;
    runCancellableNetworkTask("Loading artwork preview",gameName?gameName:"",
      [&](const std::atomic_bool &cancel){ result=griddb_download_image(url,temporary,&cancel); });
    if(result==GRIDDB_OK) preview=loadScaledTexture(temporary,previewWidth,previewHeight,true);
    previewFailed=preview==nullptr; remove(temporary.c_str()); beginScreenFx();
  };
  mkdir(COVERS_DIR,0777);
  loadPreview(0);
  for(;;){
    if(!beginUiFrame()){ releasePreview(); return -1; }
    SDL_Event event; navRepeat();
    while(pollUiEvent(event)){
      pumpStick(event); int tx=0,ty=0; TouchKind touch=touchFeed(event,&tx,&ty); int oldSelection=sel;
      if(touchScrollList(touch,sel,top,(int)artworks.size(),visible)){ if(sel!=oldSelection) loadPreview(sel); continue; }
      if(touch==TOUCH_TAP){
        if(ty>=SH-48){ releasePreview(); return -1; }
        if(tx>=listX&&tx<listX+listWidth) for(int row=0;row<visible&&top+row<(int)artworks.size();row++){
          int itemY=startY+row*rowHeight;
          if(ty>=itemY&&ty<itemY+rowHeight){ sel=top+row; if(loaded!=sel) loadPreview(sel); break; }
        }
        continue;
      }
      if(event.type!=SDL_CONTROLLERBUTTONDOWN) continue;
      int previous=sel;
      if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_UP) sel=(sel+(int)artworks.size()-1)%(int)artworks.size();
      else if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_DOWN) sel=(sel+1)%(int)artworks.size();
      else if(event.cbutton.button==BTN_CONFIRM){ releasePreview(); return sel; }
      else if(event.cbutton.button==BTN_CANCEL){ releasePreview(); return -1; }
      if(sel<top) top=sel;
      if(sel>=top+visible) top=sel-visible+1;
      if(sel!=previous) loadPreview(sel);
    }
    drawArtworkPicker(artworks,gameName,background,sel,top,loaded==sel?preview:nullptr,loaded==sel&&previewFailed);
    drawFadeIn();
#ifdef __SWITCH2__
    drawJoyConMouseCursor();
#endif
    SDL_RenderPresent(g_ren); waitForNextFrame();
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

static void downloadCover(Game &g,const DropdownAnchor &anchor) {
  std::string key=steamGridDbKey();
  if (key.empty()) {
    if(promptAndSaveSteamGridDbKey("Enter your free SteamGridDB API key",false)) key=steamGridDbKey();
    else { toastStatic("A SteamGridDB API key is required"); return; }
  }
  mkdir(COVERS_DIR, 0777);
  std::string query=g.title;
  GridDbGameResult selectedGame;
  for(;;){
    toastStatic("Searching SteamGridDB...");
    std::vector<GridDbGameResult> matches;
    int searchResult=GRIDDB_CANCELLED;
    if(!runCancellableNetworkTask("Download cover","Searching SteamGridDB...",
       [&](const std::atomic_bool &cancel){ searchResult=griddb_search_games(key,query,matches,&cancel); })) return;
    if(searchResult==GRIDDB_NO_KEY){
      if(!promptAndSaveSteamGridDbKey("SteamGridDB API key rejected",false)) return;
      key=steamGridDbKey();
      continue;
    }
    if(searchResult!=GRIDDB_OK&&searchResult!=GRIDDB_NOT_FOUND){
      modalMessage("Cover search failed",{std::string(gridDbErrorText(searchResult))});
      return;
    }
    std::vector<std::string> labels={"Custom search..."};
    for(const auto &match:matches) labels.push_back(match.name);
    std::vector<const char*> names;
    names.reserve(labels.size());
    for(const auto &label:labels) names.push_back(label.c_str());
    int gameIndex=dropdown(anchor,names.data(),(int)names.size(),-1);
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

  toastStatic("Loading available artwork...");
  std::vector<GridDbArtwork> artworks;
  int result=GRIDDB_CANCELLED;
  if(!runCancellableNetworkTask("Download cover","Loading available artwork...",
     [&](const std::atomic_bool &cancel){ result=griddb_fetch_artworks(key,selectedGame.id,artworks,&cancel); })) return;
  if(result!=GRIDDB_OK){ modalMessage("Artwork search failed",{std::string(gridDbErrorText(result))}); return; }
  int artworkIndex=chooseCoverArtwork(artworks,selectedGame.name.c_str());
  if(artworkIndex<0) return;

  toastStatic("Downloading selected cover...");
  const bool continueArtwork=runCancellableNetworkTask("Download cover","Downloading selected cover...",
     [&](const std::atomic_bool &cancel){ result=griddb_download_image(artworks[artworkIndex].url,coverPath(g),&cancel); });
  if(result!=GRIDDB_OK){ if(continueArtwork) toastStatic("Cover download failed"); return; }
  reloadCover(g);
  storeSet(g_global,artworkKey(g,"GameId").c_str(),std::to_string(selectedGame.id).c_str());
  storeSet(g_global,artworkKey(g,"BackgroundMissing").c_str(),"false");
  storeSave(g_global,LAUNCHER_INI);
  if(!continueArtwork) return;
  std::vector<GridDbArtwork> backgrounds;
  if(!runCancellableNetworkTask("Loading background artwork",selectedGame.name.c_str(),
     [&](const std::atomic_bool &cancel){ result=griddb_fetch_backgrounds(key,selectedGame.id,backgrounds,&cancel); })) return;
  if(result==GRIDDB_NOT_FOUND){
    storeSet(g_global,artworkKey(g,"BackgroundMissing").c_str(),"true");
    storeSave(g_global,LAUNCHER_INI);
    toastStatic("Cover downloaded. No background artwork was found."); return;
  }
  if(result!=GRIDDB_OK){
    modalMessage("Background search failed",{"Cover downloaded",uiText(gridDbErrorText(result))}); return;
  }
  const int backgroundIndex=chooseCoverArtwork(backgrounds,selectedGame.name.c_str(),true);
  if(backgroundIndex<0){ toastStatic("Cover downloaded"); return; }
  runCancellableNetworkTask("Downloading selected background",selectedGame.name.c_str(),
     [&](const std::atomic_bool &cancel){ result=griddb_download_image(backgrounds[backgroundIndex].url,backgroundPath(g),&cancel); });
  if(result==GRIDDB_OK){ reloadBackground(g); toastStatic("Cover and background downloaded"); }
  else if(result!=GRIDDB_CANCELLED)
    modalMessage("Background download failed",{"Cover downloaded",uiText(gridDbErrorText(result))});
}

static void importCoverFromFile(Game &g){
  const std::string selected=browseCoverImage(parentFolder(g.path));if(selected.empty())return;
  mkdir(COVERS_DIR,0777);const std::string destination=coverPath(g),temporary=destination+".tmp";
  bool imported=false;std::string reason,detail;
  if(!runCancellableNetworkTask("Importing local cover",fileNameOf(selected),[&](const std::atomic_bool &cancel){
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
  modalMessage(LauncherLocalization::Translate("Cover import failed").data(),lines);
}

static void coverSettings(Game &g){
  int selection=0;const GameDetailLayout layout=gameDetailLayout();
  const int gap=20,height=(layout.content.h-gap)/2;
  const SDL_Rect cards[2]={{layout.content.x,layout.content.y,layout.content.w,height},
    {layout.content.x,layout.content.y+height+gap,layout.content.w,height}};
  const char *titles[2]={"Download from SteamGridDB","Import cover from file"};const char *kinds[2]={"Online artwork","Local image"};
  const char *descriptions[2]={"Search SteamGridDB and replace this game's custom cover with selected online artwork.","Choose a PNG, JPEG, WebP or BMP image from SD, USB or SMB storage. It is validated and saved safely as PNG."};
  const auto inside=[](const SDL_Rect&r,int x,int y){return x>=r.x&&x<r.x+r.w&&y>=r.y&&y<r.y+r.h;};
  const auto removeCustom=[&]{const std::string path=coverPath(g);if(!regularFileExists(path)||!confirmBox("Remove custom cover?",{uiText("The downloaded or imported cover will be deleted."),uiText("The launcher will use the game's embedded artwork when available.")}))return;
    if(remove(path.c_str())!=0&&errno!=ENOENT)modalMessage(LauncherLocalization::Translate("Cover removal failed").data(),{strerror(errno)});else{fsdevCommitDevice("sdmc");reloadCover(g);toastStatic("Custom cover removed");}};
  bool hasCustom=regularFileExists(coverPath(g));
  beginScreenFx();for(;;){
    if(!beginUiFrame())return;
    const auto drawPage = [&] {
      clearUiBackground();drawLocalizedHeader("Cover settings",g.title.c_str());
      drawGamePreview(g,layout.preview);
      for(int index=0;index<2;index++){
        const SDL_Rect &card=cards[index];const bool current=index==selection;
        glassPanel(card.x,card.y,card.w,card.h);
        if(current)drawRowHighlight(card.x+8,card.y+8,card.w-16,card.h-16);
        const int x=card.x+28,width=card.w-56;
        drawText(g_font_sm,x,card.y+24,LauncherLocalization::Translate(kinds[index]).data(),COL_HI);
        const char *title=LauncherLocalization::Translate(titles[index]).data();
        drawScrollTextL(g_font,x,card.y+62,width,title,current?COL_VAL:COL_TXT);
        drawWrapped(g_font_sm,x,card.y+112,width,fontHeight(g_font_sm)+7,
          std::max(1,(card.h-132)/(fontHeight(g_font_sm)+7)),LauncherLocalization::Translate(descriptions[index]).data(),COL_DIM);
      }
      if(hasCustom){FootItem footer[]={{"A","Choose"},{"Y","Remove custom cover"},{"B","Back"}};drawFooterHints(footer,3,SH-26);}else{FootItem footer[]={{"A","Choose"},{"B","Back"}};drawFooterHints(footer,2,SH-26);}
      drawFadeIn();
    };
    SDL_Event event;navRepeat();
    while(pollUiEvent(event)){pumpStick(event);int tx=0,ty=0;TouchKind touch=touchFeed(event,&tx,&ty);bool choose=false;
      if(touch==TOUCH_TAP){if(inside(cards[0],tx,ty)){selection=0;choose=true;}else if(inside(cards[1],tx,ty)){selection=1;choose=true;}else if(ty>=SH-40)return;}
      if(event.type==SDL_CONTROLLERBUTTONDOWN){if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_LEFT||event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_UP)selection=0;
        else if(event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_RIGHT||event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_DOWN)selection=1;
        else if(event.cbutton.button==BTN_CONFIRM)choose=true;else if(event.cbutton.button==SDL_CONTROLLER_BUTTON_X&&hasCustom){removeCustom();hasCustom=regularFileExists(coverPath(g));beginScreenFx();}else if(event.cbutton.button==BTN_CANCEL)return;}
      if(choose){if(selection==0)downloadCover(g,{cards[0],drawPage});else importCoverFromFile(g);hasCustom=regularFileExists(coverPath(g));beginScreenFx();}}
    drawPage();
    presentUi();
    waitForNextFrame();
  }
}
// Fetches the Vita3K compatibility database into CACHE_DIR. The emulator reads
// the very same file at boot (switch_bootstrap.cpp calls compat::load_from_disk
// on its cache path), so one download serves both processes.
static void downloadCompatibilityDatabase(){
  if(!g_networkReady){toastStatic("No network connection is available");return;}
  int result=COMPATDB_NO_NET;
  if(!runCancellableNetworkTask("Compatibility database",
        "Checking Vita3K for a newer compatibility database",
        [&](const std::atomic_bool &cancel){result=compatdb_update(CACHE_DIR,&cancel);}))
    return;
  switch(result){
    case COMPATDB_OK:{
      char message[128];
      snprintf(message,sizeof(message),"%d titles in the compatibility database",compatdb_count());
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
  std::atomic_int ok{0},fail{0};
  std::vector<ArtworkResult> downloaded;
  const std::string detail=std::to_string(pending.size())+" "+uiText("games queued");
  std::atomic_int lastResult{GRIDDB_OK};
  const bool finished=runCancellableNetworkTask("Downloading artwork",detail.c_str(),[&](const std::atomic_bool &taskCancel){
    for(const auto &job:pending){
      if(taskCancel.load(std::memory_order_acquire)) break;
      ArtworkResult saved;saved.gameKey=job.gameKey;saved.id=job.id;
      int result=GRIDDB_OK;
      if(saved.id<=0){
        std::vector<GridDbGameResult> matches;
        result=griddb_search_games(key,job.title,matches,&taskCancel);
        if(result==GRIDDB_OK) saved.id=matches.front().id;
      }
      if(result!=GRIDDB_OK){
        lastResult=result;
        if(result!=GRIDDB_CANCELLED) fail.fetch_add(1,std::memory_order_relaxed);
        if(result==GRIDDB_NO_KEY) break;
        continue;
      }
      bool failed=false;
      if(!job.cover.empty()){
        std::vector<GridDbArtwork> artworks;
        result=griddb_fetch_artworks(key,saved.id,artworks,&taskCancel);
        if(result==GRIDDB_OK) result=griddb_download_image(artworks.front().url,job.cover,&taskCancel);
        saved.cover=result==GRIDDB_OK;
        failed=result!=GRIDDB_OK&&result!=GRIDDB_CANCELLED;
      }
      if(!job.background.empty()&&!taskCancel.load(std::memory_order_acquire)){
        result=griddb_fetch_background(key,saved.id,job.background,&taskCancel);
        saved.background=result==GRIDDB_OK;saved.backgroundMissing=result==GRIDDB_NOT_FOUND;
        failed|=result!=GRIDDB_OK&&result!=GRIDDB_NOT_FOUND&&result!=GRIDDB_CANCELLED;
      }
      if(saved.cover||saved.background) ok.fetch_add(1,std::memory_order_relaxed);
      if(failed) fail.fetch_add(1,std::memory_order_relaxed);
      downloaded.emplace_back(std::move(saved));
      lastResult=result;
      if(result==GRIDDB_NO_KEY) break;
    }
  });
  for(const auto &saved:downloaded) if(Game *game=findGameByKey(saved.gameKey)){
    storeSet(g_global,artworkKey(*game,"GameId").c_str(),std::to_string(saved.id).c_str());
    if(saved.background||saved.backgroundMissing)
      storeSet(g_global,artworkKey(*game,"BackgroundMissing").c_str(),saved.backgroundMissing?"true":"false");
    if(saved.cover) reloadCover(*game);
    if(saved.background) reloadBackground(*game);
  }
  storeSave(g_global,LAUNCHER_INI);
  if(lastResult.load()==GRIDDB_NO_KEY)
    modalMessageStatic("SteamGridDB API key rejected",{"Update the saved API key in Launcher settings."});
  char message[128]; snprintf(message,sizeof(message),tr("Artwork: %d updated, %d failed%s"),ok.load(),fail.load(),finished?"":tr(" (cancelled)"));
  toast(message);
}


// Pick an image for the forwarder icon: the game's Vita icon, its cover, or SteamGridDB icons.
static bool pickIcon(Game &g, char *outPath, size_t outSize) {
  std::string base = std::string(DATA_DIR) + "/forwarders", tmp = base + "/iconpick";
  mkdir(base.c_str(),0777); mkdir(tmp.c_str(),0777);
  if(DIR*d=opendir(tmp.c_str())){ struct dirent*e; while((e=readdir(d))) if(e->d_name[0]!='.') remove((tmp+"/"+std::string(e->d_name)).c_str()); closedir(d); }
  std::vector<std::string> paths; struct stat st;
  if(!g.iconPath.empty() && stat(g.iconPath.c_str(),&st)==0) paths.push_back(g.iconPath);
  { std::string cp=coverPath(g); if(stat(cp.c_str(),&st)==0) paths.push_back(cp); }
  std::string key = storeGet(g_global,"Wrapper/SteamGridDBKey","");
  if(!key.empty()){
    int nf=0;
    runCancellableNetworkTask("Choose an icon","Fetching icons for "+g.title,
      [&](const std::atomic_bool &cancel){nf=griddb_fetch_icons(key,g.title,tmp,14,&cancel);});
    for(int i=0;i<nf;i++){ char p[300]; snprintf(p,sizeof(p),"%s/gicon_%d.png",tmp.c_str(),i); paths.push_back(p); }
  }
  if(paths.empty()){ toastStatic("No icon found - add a SteamGridDB key or download a cover first"); return false; }
  int n=(int)paths.size(); std::vector<SDL_Texture*> tex(n,nullptr);
  for(int i=0;i<n;i++) tex[i]=IMG_LoadTexture(g_ren,paths[i].c_str());
  const int cols=std::max(1,std::min(n,g_launcherPortrait?3:5)),rows=(n+cols-1)/cols;
  const int gap=24,top=topBarH()+32,bottom=SH-settingsFooterReserve()-12;
  const int cell=std::min({200,(SW-96-(cols-1)*gap)/cols,(bottom-top-(rows-1)*gap)/rows});
  const int x0=(SW-(cols*cell+(cols-1)*gap))/2,y0=top+(bottom-top-rows*cell-(rows-1)*gap)/2;
  int sel=0, chosen=-1; bool done=false; beginScreenFx();
  while(!done){
    if (!beginUiFrame()) break;
    SDL_Event e; navRepeat();
    while(pollUiEvent(e)){ pumpStick(e);
      int tx=0,ty=0;TouchKind touch=touchFeed(e,&tx,&ty);
      if(touch==TOUCH_TAP){
        if(ty>=SH-48){done=true;continue;}
        for(int i=0;i<n;i++){
          int row=i/cols,column=i%cols,x=x0+column*(cell+gap),y=y0+row*(cell+gap);
          if(tx>=x&&tx<x+cell&&ty>=y&&ty<y+cell){sel=i;chosen=i;done=true;break;}
        }
        continue;
      }
      if(e.type!=SDL_CONTROLLERBUTTONDOWN) continue;
      switch(e.cbutton.button){
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: sel=(sel+1)%n; break;
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  sel=(sel+n-1)%n; break;
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN:  sel=(sel+cols)%n; break;
        case SDL_CONTROLLER_BUTTON_DPAD_UP:    sel=(sel-cols+n)%n; break;
        case BTN_CONFIRM: chosen=sel; done=true; break;
        case BTN_CANCEL:  done=true; break;
      }
    }
    clearUiBackground();
    drawLocalizedHeader("Choose an icon", g.title.c_str());
    for(int i=0;i<n;i++){ int r=i/cols,c=i%cols, x=x0+c*(cell+gap), y=y0+r*(cell+gap);
      if(i==sel)roundedPanel(x-8,y-8,cell+16,cell+16,COL_PANEL,COL_SEL);
      else glassPanel(x-8,y-8,cell+16,cell+16);
      fillRect(x,y,cell,cell,COL_CARD);
      if(tex[i]){ SDL_Rect d{x,y,cell,cell}; SDL_RenderCopy(g_ren,tex[i],nullptr,&d); }
      else drawTextC(g_font_sm,x+cell/2,y+cell/2,"?",COL_DIM);
    }
    FootItem footer[]={{"A","Use icon"},{"B","Back"}};
    drawFooterHints(footer,2,SH-26);
    drawFadeIn(); presentUi(); waitForNextFrame();
  }
  for(auto t:tex) if(t) SDL_DestroyTexture(t);
  if(chosen>=0 && chosen<n){ snprintf(outPath,outSize,"%s",paths[chosen].c_str()); return true; }
  return false;
}

// Create + auto-install a HOME shortcut. Single window: icon on the left (A opens the picker),
// name on the right (auto-filled, A edits), and a Create button. Author and
// version are preserved from the launcher's bundled NACP.
static void forwarderWizard(Game &g) {
#ifdef __SWITCH2__
  // Installing a forwarder needs ns, ncm and spl, which kaiHEN does not provide (forwarder.cpp).
  modalMessage("Shortcut unavailable", { g.title, "", uiText("HOME menu shortcuts are not available on the Switch 2.") });
  return;
#endif
  char name[256]; snprintf(name,sizeof(name),"%s",g.title.c_str());
  char icon[300]={0};
  // Same candidates and the same rule the library grid uses: take the first
  // image that actually decodes, not merely the first that exists. A cover that
  // is present but unreadable would otherwise reach the icon converter.
  for(const std::string &candidate:coverCandidatePaths(g)){
    if(SDL_Surface *probe=IMG_Load(candidate.c_str())){
      SDL_FreeSurface(probe);
      snprintf(icon,sizeof(icon),"%s",candidate.c_str());
      break;
    }
  }
  SDL_Texture *iconTex = icon[0] ? IMG_LoadTexture(g_ren, icon) : nullptr;

  const GameDetailLayout layout=gameDetailLayout();
  const int isz=g_launcherPortrait?200:260,ix=layout.preview.x+(layout.preview.w-isz)/2;
  const int iy=layout.preview.y+(layout.preview.h-isz)/2;
  const SDL_Rect panel={layout.content.x,layout.content.y+(layout.content.h-280)/2,layout.content.w,280};
  const int rx=panel.x+24,rw=panel.w-48,nameY=panel.y+32,createY=panel.y+164;
  const int fieldH=86,createH=68;
  int sel=0; bool done=false; beginScreenFx();              // 0 icon, 1 name, 2 create

  auto edit=[&](const char *hdr, char *buf, size_t sz){ char b[256]; if(promptText(hdr, buf, b, sizeof(b)) && b[0]) snprintf(buf,sz,"%.*s",(int)sz-1,b); };
  auto build=[&](){
    if(!icon[0]){ toastStatic("Pick an icon first"); return; }
    clearUiBackground();
    drawLocalizedHeader("Creating HOME shortcut", g.title.c_str());
    drawTextC(g_font, SW/2, SH/2, "Building + installing forwarder...", COL_TXT);
    presentUi();
    appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad);
    char err[256]={0}; bool ok=forwarder_create(g.key,name,icon,err,sizeof(err));
    appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
    if(ok){ toastStatic("HOME shortcut installed"); done=true; }
    else modalMessage("Shortcut failed", { err[0]?err:uiText("Unknown error"), "", uiText("A HOME forwarder needs sigpatches on your CFW.") });
    beginScreenFx();
  };
  auto activate=[&](){
    if(sel==0){ char p[300]; if(pickIcon(g,p,sizeof(p))){ snprintf(icon,sizeof(icon),"%s",p); if(iconTex)SDL_DestroyTexture(iconTex); iconTex=IMG_LoadTexture(g_ren,icon); } beginScreenFx(); }
    else if(sel==1) edit("Shortcut name", name, sizeof(name));
    else build();
  };

  while(!done){
    if (!beginUiFrame()) break;
    SDL_Event e; navRepeat();
    while(pollUiEvent(e)){
      pumpStick(e);
      { int tx=0,ty=0; TouchKind tk=touchFeed(e,&tx,&ty);
        if(tk==TOUCH_TAP){
          if(tx>=ix&&tx<ix+isz&&ty>=iy&&ty<iy+isz){ sel=0; activate(); }
          else if(tx>=rx-10&&tx<rx+rw+10&&ty>=nameY-6&&ty<nameY+fieldH){ sel=1; activate(); }
          else if(tx>=rx-10&&tx<rx+rw+10&&ty>=createY-6&&ty<createY+createH){ sel=2; activate(); }
          else if(ty>=SH-40) done=true;
          continue;
        }
      }
      if(e.type!=SDL_CONTROLLERBUTTONDOWN) continue;
      switch(e.cbutton.button){
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT:  sel=0; break;                 // icon is on the left
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: if(sel==0) sel=1; break;      // back to the fields
        case SDL_CONTROLLER_BUTTON_DPAD_UP:    sel=(sel==0)?2:(sel==1?2:1); break;
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN:  sel=(sel==0)?1:(sel==2?1:2); break;
        case BTN_CONFIRM: activate(); break;
        case BTN_CANCEL:  done=true; break;
      }
    }
    clearUiBackground();
    drawLocalizedHeader("Create HOME shortcut", g.title.c_str());
    drawArtworkPreview(iconTex,{ix,iy,isz,isz},sel==0);
    drawTextC(g_font_sm,ix+isz/2,iy+isz+20,LauncherLocalization::Translate("Icon").data(),sel==0?COL_VAL:COL_DIM);
    glassPanel(panel.x,panel.y,panel.w,panel.h);
    roundedRect(rx-10,nameY-6,rw+20,fieldH,4,COL_CARD);
    if(sel==1)drawRowHighlight(rx-10,nameY-6,rw+20,fieldH);
    drawText(g_font_sm,rx+8,nameY+4,LauncherLocalization::Translate("Name").data(),COL_HI);
    drawScrollTextL(g_font,rx+8,nameY+34,rw-16,name,sel==1?COL_VAL:COL_TXT);
    roundedRect(rx-10,createY-6,rw+20,createH,4,COL_CARD);
    if(sel==2)drawRowHighlight(rx-10,createY-6,rw+20,createH);
    drawTextC(g_font,rx+rw/2,createY-6+(createH-fontHeight(g_font))/2,
      LauncherLocalization::Translate("Create shortcut").data(),sel==2?COL_VAL:COL_TXT);
    FootItem footer[]={{"A",sel==2?"Create shortcut":"Edit"},{"B","Back"}};
    drawFooterHints(footer,2,SH-26);
    drawFadeIn(); presentUi(); waitForNextFrame();
  }
  if(iconTex) SDL_DestroyTexture(iconTex);
}

// Recursively delete a directory tree (a Vita app is a folder under ux0/app).
static void rmrf(const std::string &path) {
  if (DIR *d = opendir(path.c_str())) {
    struct dirent *e;
    while ((e = readdir(d))) {
      if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
      std::string c = path + "/" + e->d_name;
      struct stat st;
      if (stat(c.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) rmrf(c);
      else remove(c.c_str());
    }
    closedir(d);
  }
  rmdir(path.c_str());
}

enum GameMenuRow {
  GAME_LAUNCH, GAME_SETTINGS, GAME_RENAME, GAME_COVER, GAME_FAVORITE,
  GAME_COLLECTIONS, GAME_FORWARDER, GAME_CLEAR_CACHE, GAME_CLEAR_SETTINGS,
  GAME_DELETE, GAME_MENU_COUNT
};
static const char *GAME_MENU_ITEMS[]={"Launch","Per-game settings","Rename game","Cover settings",
  "Favorite","Collections","Create HOME shortcut","Clear cache","Clear per-game settings","Delete game (remove from SD)"};
static_assert(std::size(GAME_MENU_ITEMS)==GAME_MENU_COUNT);
struct GameMenuLayout {
  GameDetailLayout detail;
  int start,rowHeight;
  int rowY(int index)const{return start+index*rowHeight+(index>=GAME_CLEAR_CACHE?56:0);}
};
static GameMenuLayout gameMenuLayout(){
  const GameDetailLayout detail=gameDetailLayout();
  const int rowHeight=std::max(32,std::min(settingsRowH(),(detail.content.h-44-56-8)/GAME_MENU_COUNT));
  const int height=GAME_MENU_COUNT*rowHeight+56+44+8;
  return {detail,detail.content.y+44+std::max(0,(detail.content.h-height)/2),rowHeight};
}
static void drawGameMenu(Game &game,int selection){
  const GameMenuLayout layout=gameMenuLayout();const SDL_Rect &menu=layout.detail.content;
  clearUiBackground();
  drawPageHeader(game.title.c_str(),LauncherLocalization::Translate("Game menu").data(),game.title_id.c_str());
  drawGamePreview(game,layout.detail.preview);
  drawSectionHeading("General",menu.x,layout.start-44,menu.w);
  glassPanel(menu.x-8,layout.start-8,menu.w+16,GAME_CLEAR_CACHE*layout.rowHeight+16);
  drawSectionHeading("Manage game",menu.x,layout.rowY(GAME_CLEAR_CACHE)-44,menu.w);
  glassPanel(menu.x-8,layout.rowY(GAME_CLEAR_CACHE)-8,menu.w+16,(GAME_MENU_COUNT-GAME_CLEAR_CACHE)*layout.rowHeight+16);
  const float target=(float)(layout.rowY(selection)+2);
  g_hy=(!g_uiAnimations||g_hy<0)?target:g_hy+(target-g_hy)*0.30f;
  drawRowHighlight(menu.x,(int)g_hy,menu.w,layout.rowHeight-4);
  for(int index=0;index<GAME_MENU_COUNT;index++){
    const bool current=index==selection,submenu=index==GAME_SETTINGS||index==GAME_COVER||index==GAME_COLLECTIONS||index==GAME_FORWARDER;
    const SDL_Color color=index==GAME_DELETE?SDL_Color{238,135,135,255}:current?COL_VAL:COL_TXT;
    drawSettingsRowText(LauncherLocalization::Translate(GAME_MENU_ITEMS[index]).data(),submenu?">":"",
      layout.rowY(index),menu.w,menu.x+24,menu.x+menu.w-24,current,color,current?COL_VAL:COL_DIM,false,layout.rowHeight,
      index==GAME_FAVORITE?rowSwitch(g_favoriteGames.count(game.key)!=0):RowSwitch::None);
  }
  FootItem footer[]={{"A",selection==GAME_LAUNCH?"Launch":selection==GAME_FAVORITE?"Toggle":"Select"},{"B","Back"}};
  drawFooterHints(footer,2,SH-26);
}

static int perGameMenu(Game &g, SDL_GameController *pad) {
  const int n=GAME_MENU_COUNT;
  int sel=GAME_LAUNCH;
  // load this game's override store
  std::string gp = std::string(GAMECFG_DIR) + "/" + g.key + ".ini";
  storeLoad(g_game, gp.c_str());
  beginScreenFx();
  for(;;){
    if (!beginUiFrame()) return 0;
    const GameMenuLayout layout=gameMenuLayout();
    SDL_Event e;
    navRepeat();
    while(pollUiEvent(e)){
      pumpStick(e);
      { int tx=0,ty=0; TouchKind tk=touchFeed(e,&tx,&ty);              // touchscreen
        if(tk==TOUCH_TAP){
          if(ty<topBarH()||ty>=SH-40){ return 0; }
          const SDL_Rect &menu=layout.detail.content;
          if(tx<menu.x||tx>=menu.x+menu.w)continue;
          for(int i=0;i<n;i++){ const int rowTop=layout.rowY(i);
            if(ty>=rowTop && ty<rowTop+layout.rowHeight){ sel=i;
            SDL_Event a; memset(&a,0,sizeof(a)); a.type=SDL_CONTROLLERBUTTONDOWN; a.cbutton.button=BTN_CONFIRM; SDL_PushEvent(&a); break; } }
          continue;
        }
      }
      if(e.type!=SDL_CONTROLLERBUTTONDOWN) continue;
      switch(e.cbutton.button){
        case SDL_CONTROLLER_BUTTON_DPAD_UP: sel=(sel+n-1)%n; break;
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN: sel=(sel+1)%n; break;
        case BTN_CANCEL: return 0;
        case BTN_CONFIRM:
          if(sel==GAME_LAUNCH) return 1;
          else if(sel==GAME_SETTINGS){
            g_active=&g_game;
            runSettingsRoot(pad,g.title.c_str());   // edits only write changed keys into g_game
            g_active=&g_global;
            mkdir(GAMECFG_DIR,0777);
            storeSave(g_game, gp.c_str());
            g.hasCfg = !g_game.kv.empty();
            beginScreenFx();
          }
          else if(sel==GAME_RENAME){                          // rename (software keyboard)
            char buf[128];
            if(promptText("Rename game", g.title.c_str(), buf, sizeof(buf))){
              g.title = buf;
              storeSet(g_titles, g.key.c_str(), buf);
              storeSave(g_titles, TITLES_INI);
            }
          }
          else if(sel==GAME_COVER){ coverSettings(g); beginScreenFx(); }
          else if(sel==GAME_FAVORITE){
            if(!g_favoriteGames.erase(g.key))g_favoriteGames.insert(g.key);
            saveLibraryOrganization();
            rebuildVisibleGames();
          }
          else if(sel==GAME_COLLECTIONS){
            const SDL_Rect &menu=layout.detail.content;
            editGameCollections(g,{{menu.x,layout.rowY(sel),menu.w,layout.rowHeight},
                                   [&] { drawGameMenu(g,sel); }});
          }
          else if(sel==GAME_FORWARDER){ forwarderWizard(g); beginScreenFx(); }
          else if(sel==GAME_CLEAR_CACHE){
            if(confirmBox("Clear cache?", { g.title, "", uiText("Deletes compiled shaders and shader logs."), uiText("Save data and game files are not changed.") })){
              rmrf(std::string(CACHE_DIR)+"/shaders/"+g.title_id);
#ifdef __SWITCH2__
              rmrf(std::string(CACHE_DIR)+"/shaders-nx2/"+g.title_id);
              rmrf(std::string(CACHE_DIR)+"/shaders-drako3d/"+g.title_id);
#else
              rmrf(std::string(CACHE_DIR)+"/shaders-deko3d/"+g.title_id);
#endif
              rmrf(std::string(CACHE_DIR)+"/shaderlog/"+g.title_id); // compatibility with older layouts
              rmrf(std::string(DATA_DIR)+"/shaderlog/"+g.title_id);
              toastStatic("Cache cleared"); beginScreenFx();
            }
          }
          else if(sel==GAME_CLEAR_SETTINGS){ g_game.kv.clear(); remove(gp.c_str()); g.hasCfg=false; toastStatic("Per-game settings cleared"); beginScreenFx(); }
          else if(sel==GAME_DELETE){                          // delete the app folder from the SD entirely
            if(confirmBox("Delete game?", { g.title, "", uiText("This permanently deletes the game from the SD card."),
                                            uiText("This cannot be undone.") })){
              rmrf(g.path);                         // ux0/app/<TITLEID> tree
              remove(coverPath(g).c_str());
              remove(backgroundPath(g).c_str());
              remove(gp.c_str());                   // its per-game settings
              storeRemove(g_titles, g.key.c_str()); storeSave(g_titles, TITLES_INI);  // rename entry
              storeRemove(g_recent, g.key.c_str()); storeSave(g_recent, RECENT_INI);  // play history
              toastStatic("Game deleted");
              return 2;                              // tell the caller to re-scan
            }
          }
          break;
      }
    }
    drawGameMenu(g,sel);
    drawFadeIn();
    presentUi();
    waitForNextFrame();
  }
}


// cover grid (main screen). Returns the chosen game index, or -1 to quit.
// ---------------------------------------------------------------------------
// The grid and touch targets share the same layout.
static std::string libraryTabLabel(int tab){
  static const char *labels[]={"Recent","All games","Favorites"};
  return tab>=0&&tab<libraryTabCount()?uiText(labels[tab]):std::string{};
}

enum class LibraryIcon { Recent, Games, Favorite, Settings };

static void drawLibraryIcon(LibraryIcon icon,int cx,int cy,int size,SDL_Color color){
  if(icon==LibraryIcon::Settings){
    const int thickness=std::max(2,size/12),spacing=std::max(4,size/3);
    const int knobOffsets[]={size/5,-size/4,size/10};
    for(int row=0;row<3;row++){
      const int y=cy+(row-1)*spacing;
      roundedRect(cx-size/2,y-thickness/2,size,thickness,thickness/2,color);
      roundedRect(cx+knobOffsets[row]-thickness,y-spacing/3,thickness*2,
                  std::max(thickness*2,spacing*2/3),thickness,color);
    }
  } else if(icon==LibraryIcon::Games){
    const int cell=std::max(3,size/4),gap=std::max(2,size/7);
    for(int row=0;row<2;row++) for(int column=0;column<3;column++)
      roundedRect(cx-(3*cell+2*gap)/2+column*(cell+gap),cy-(2*cell+gap)/2+row*(cell+gap),cell,cell,1,color);
  } else {
    const int points=icon==LibraryIcon::Favorite?10:48;
    const auto point=[&](int index,float radius){
      const float angle=index*6.2831853f/points-1.5707963f;
      if(icon==LibraryIcon::Favorite&&index%2) radius*=0.45f;
      return SDL_FPoint{cx+std::cos(angle)*radius,cy+std::sin(angle)*radius};
    };
    std::array<SDL_Vertex,288> vertices;
    int count=0;
    for(int i=0;i<points;i++){
      const SDL_FPoint outer=point(i,size*0.5f),next=point(i+1,size*0.5f);
      if(icon==LibraryIcon::Favorite){
        vertices[count++]={{(float)cx,(float)cy},color,{0,0}};
        vertices[count++]={outer,color,{0,0}}; vertices[count++]={next,color,{0,0}};
      } else {
        const SDL_FPoint inner=point(i,size*0.5f-2),innerNext=point(i+1,size*0.5f-2);
        vertices[count++]={outer,color,{0,0}}; vertices[count++]={next,color,{0,0}};
        vertices[count++]={inner,color,{0,0}}; vertices[count++]={inner,color,{0,0}};
        vertices[count++]={next,color,{0,0}}; vertices[count++]={innerNext,color,{0,0}};
      }
    }
    SDL_RenderGeometry(g_ren,nullptr,vertices.data(),count,nullptr,0);
    if(icon==LibraryIcon::Recent){
      fillRect(cx-1,cy-size/3,2,size/3+1,color);
      fillRect(cx,cy-1,size/4,2,color);
    }
  }
}

struct LibraryHeaderLayout {
  std::array<SDL_Rect,3> tabs;
  SDL_Rect settings;
};

static LibraryHeaderLayout libraryHeaderLayout(){
  LibraryHeaderLayout layout{};
  int x=40;
  for(int tab=0;tab<libraryTabCount();tab++){
    const std::string label=libraryTabLabel(tab);
    const int width=28+(int)std::lround((12+textW(g_font,label.c_str()))*g_libraryTabOpen[tab]);
    layout.tabs[tab]={x-12,22,width+24,48};
    x+=width+32;
  }
  layout.settings={SW-82,22,54,48};
  return layout;
}

static int libraryHeaderHit(int x,int y){
  const LibraryHeaderLayout layout=libraryHeaderLayout();
  SDL_Point point{x,y};
  if(SDL_PointInRect(&point,&layout.settings)) return libraryTabCount();
  for(size_t index=0;index<layout.tabs.size();index++)
    if(SDL_PointInRect(&point,&layout.tabs[index])) return (int)index;
  return -1;
}

struct GLay { int cols, rows, cw, chh, gapx, gapy, x0, y0, titleH; };
static GLay gridLayout(){
  GLay g;
  g.gapx=32; g.gapy=20; g.titleH=g_showGameTitles?fontHeight(g_font_sm):0;
  // Reserve space for wrapped footer hints.
  const auto hints=libraryFooter();
  int topBar=112,footer=std::max(88,measureFooter(hints.data(),(int)hints.size()).height+32);
  const bool recent=g_libraryView==LibraryView::Recent;
  g.rows=recent?1:g_gridRows;
  int availH = SH - topBar - footer;
  int caption=g.titleH?g.titleH+8:0;
  int maxCoverH=(availH-(g.rows-1)*g.gapy-g.rows*caption)/g.rows;
  if(maxCoverH<72) maxCoverH=72;
  int margin = 56;
  int autoWidth=maxCoverH*2/3;
  g.cols=recent?5:g_gridColumns;
  if(g_launcherPortrait&&!recent){
    const int capacity=g_gridColumns*g_gridRows;long long best=-1;
    for(int columns=1;columns<=capacity;columns++){
      if(capacity%columns)continue;
      const int rows=capacity/columns,width=(SW-64-(columns-1)*g.gapx)/columns;
      const int height=(availH-(rows-1)*g.gapy-rows*caption)/rows;
      if(width<48||height<72)continue;
      const int h=std::min(height,width*3/2);const long long area=(long long)h*(h*2/3);
      if(area>best){best=area;g.cols=columns;g.rows=rows;}
    }
    maxCoverH=std::max(72,(availH-(g.rows-1)*g.gapy-g.rows*caption)/g.rows);
    autoWidth=maxCoverH*2/3;
  }

  int maxCoverW=(SW-2*margin-(g.cols-1)*g.gapx)/g.cols;
  g.cw=std::max(48,std::min(autoWidth,maxCoverW));
  g.chh=std::min(maxCoverH,g.cw*3/2);
  g.cw=g.chh*2/3;
  int gridW = g.cols*g.cw + (g.cols-1)*g.gapx;
  g.x0 = (SW - gridW)/2;
  int gridH=g.rows*(g.chh+caption)+(g.rows-1)*g.gapy;
  g.y0=topBar+std::max(0,(availH-gridH)/2);
  return g;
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
  drawGradient({0,0,SW,140},{0,0,0,110},{0,0,0,0});
  const LibraryHeaderLayout layout=libraryHeaderLayout();
  for(int tab=0;tab<libraryTabCount();tab++){
    const SDL_Rect &rect=layout.tabs[tab];
    const bool focused=g_libraryHeaderFocused&&g_libraryHeaderSelection==tab;
    const SDL_Color color=tab==libraryTabIndex()||focused?COL_TXT:COL_DIM;
    if(focused) roundedPanel(rect.x,rect.y,rect.w,rect.h,{255,255,255,8},COL_SEL,14,2);
    drawLibraryIcon(tab==0?LibraryIcon::Recent:tab==1?LibraryIcon::Games:LibraryIcon::Favorite,rect.x+26,46,28,color);
    if(rect.w>52){
      const SDL_Rect clip{rect.x+52,rect.y,rect.w-52,rect.h};
      SDL_RenderSetClipRect(g_ren,&clip);
      drawText(g_font,clip.x,46-fontHeight(g_font)/2,libraryTabLabel(tab).c_str(),color);
      SDL_RenderSetClipRect(g_ren,nullptr);
    }
  }
  const bool focused=g_libraryHeaderFocused&&g_libraryHeaderSelection==libraryTabCount();
  if(focused) roundedPanel(layout.settings.x,layout.settings.y,layout.settings.w,layout.settings.h,{255,255,255,8},COL_SEL,14,2);
  drawLibraryIcon(LibraryIcon::Settings,layout.settings.x+27,46,28,focused?COL_TXT:COL_DIM);
}

struct RecentLayout { int x,y,focusedWidth,width,titleY; };

static RecentLayout recentLayout(){
  const int y=g_launcherPortrait?std::max(126,SH/5):126;
  return {40,y,240,200,g_launcherPortrait?y+388:440};
}

static SDL_Rect recentCoverRect(int index,const RecentLayout &layout){
  const float slot=index-g_recentPosition;
  const float focus=std::max(0.0f,1.0f-std::fabs(slot));
  const int step=layout.width+18,expanded=layout.focusedWidth+16-step;
  const int x=layout.x+(int)std::lround(slot*step+std::clamp(slot,0.0f,1.0f)*expanded);
  const int width=layout.width+(int)std::lround((layout.focusedWidth-layout.width)*focus);
  return {x,layout.y,width,width*3/2};
}

static int gridHitTest(int px,int py,int top,int selection){
  const int n=(int)g_visibleGames.size();
  if(g_libraryView==LibraryView::Recent){
    const RecentLayout recent=recentLayout();
    SDL_Point point{px,py};
    if(selection>=0&&selection<n){
      const SDL_Rect rect=recentCoverRect(selection,recent);
      if(SDL_PointInRect(&point,&rect)) return selection;
    }
    for(int index=std::max(0,(int)std::floor(g_recentPosition)-1);index<std::min(n,(int)std::ceil(g_recentPosition)+6);index++){
      const SDL_Rect rect=recentCoverRect(index,recent);
      if(SDL_PointInRect(&point,&rect)) return index;
    }
    return -1;
  }
  GLay L=gridLayout();
  int rowStride=L.chh+(L.titleH?L.titleH+8:0)+L.gapy;
  for(int r=0;r<L.rows;r++) for(int c=0;c<L.cols;c++){
    int idx=(top+r)*L.cols+c; if(idx>=n) continue;
    int x=L.x0+c*(L.cw+L.gapx), y=L.y0+r*rowStride;
    if(px>=x-4 && px<x+L.cw+4 && py>=y-4 && py<y+L.chh+(L.titleH?L.titleH+8:0)) return idx;
  }
  return -1;
}


static void drawTitleCell(int cx,int cellW,int y,const std::string&title,bool sel,SDL_Color col){
  TTF_Font*f=g_font_sm;
  int tw=textW(f,title.c_str());
  if(tw<=cellW){ drawTextC(f,cx,y,title.c_str(),col); return; }
  int x0=cx-cellW/2;
  if(!sel){
    const std::string &shortened=ellipsizedText(f,title,cellW);
    drawTextC(f,cx,y,shortened.c_str(),col);
    return;
  }
  drawScrollTextL(f,x0,y,cellW,title.c_str(),col);
}

static void drawScrollTextR(TTF_Font*f,int xRight,int y,int maxW,const char*s,SDL_Color c){
  if(maxW<=0 || !s || !*s) return;
  int tw=textW(f,s);
  if(tw<=maxW){ drawTextR(f,xRight,y,s,c); return; }
  int x0=xRight-maxW;
  SDL_Rect clip={x0,y-2,maxW,(f?fontHeight(f):26)+6};
  SDL_RenderSetClipRect(g_ren,&clip);
  drawText(f,x0-textScrollOffset(x0,y,tw-maxW,s),y,s,c);
  SDL_RenderSetClipRect(g_ren,nullptr);
}
static void drawScrollTextL(TTF_Font*f,int x,int y,int maxW,const char*s,SDL_Color c){
  if(maxW<=0 || !s || !*s) return;
  int tw=textW(f,s);
  if(tw<=maxW){ drawText(f,x,y,s,c); return; }
  SDL_Rect clip={x,y-2,maxW,(f?fontHeight(f):26)+6};
  SDL_RenderSetClipRect(g_ren,&clip);
  drawText(f,x-textScrollOffset(x,y,tw-maxW,s),y,s,c);
  SDL_RenderSetClipRect(g_ren,nullptr);
}



static void drawLibraryCover(Game &game,const SDL_Rect &rect,bool selected){
  const int x=rect.x,y=rect.y,w=rect.w,h=rect.h;
  ensureCover(game,true);
  fillRect(x+4,y+6,w,h,(SDL_Color){0,0,0,55});
  fillRect(x+2,y+3,w,h,(SDL_Color){0,0,0,70});
  if(game.cover){
    const Uint32 elapsed=SDL_GetTicks()-game.coverAt;
    const Uint8 opacity=!g_uiAnimations?255:elapsed<180?(Uint8)(255*elapsed/180):255;
    SDL_SetTextureAlphaMod(game.cover,opacity);
    const Uint8 tint=selected?255:225;
    SDL_SetTextureColorMod(game.cover,tint,tint,tint);
    SDL_RenderCopy(g_ren,game.cover,nullptr,&rect);
  } else {
    fillRect(x,y,w,h,COL_CARD);
    drawTextC(g_font_sm,x+w/2,y+h/2-8,fittedText(g_font_sm,tr("NO COVER"),w-12).c_str(),COL_DIM);
  }
  border(x,y,w,h,1,(SDL_Color){12,13,18,255});
  fillRect(x,y,w,1,(SDL_Color){255,255,255,26});
  if(selected) border(x-3,y-3,w+6,h+6,2,COL_SEL);
  if(g_showRegionFlags&&game.region>0&&g_flag[game.region]){
    const int fw=std::clamp(w*26/100,16,30),fh=fw*2/3;
    SDL_Rect flag{x+6,y+6,fw,fh}; SDL_RenderCopy(g_ren,g_flag[game.region],nullptr,&flag);
    border(flag.x,flag.y,fw,fh,1,(SDL_Color){10,12,18,255});
  }
  if(g_showCustomSettingsBadges&&game.hasCfg){
    const int size=26,icon=18,bx=x+w-size-6,by=y+6;
    roundedPanel(bx,by,size,size,{8,12,24,232},{235,239,247,80},size/2);
    drawLibraryIcon(LibraryIcon::Settings,bx+size/2,by+size/2,icon,COL_TXT);
  }
  if(g_showCompatBadges&&compatdb_loaded()){
    const int state=compatdb_state(game.title_id);
    if(state!=COMPAT_UNKNOWN){unsigned char rgb[3];compatdb_state_color(state,rgb);
      const int size=std::max(12,w/11);fillRect(x+8,y+h-size-8,size,size,{rgb[0],rgb[1],rgb[2],255});}
  }
  if(g_favoriteGames.count(game.key)){
    roundedRect(x+w-31,y+h-31,26,26,13,(SDL_Color){8,12,24,225});
    drawLibraryIcon(LibraryIcon::Favorite,x+w-18,y+h-18,18,COL_VAL);
  }
}

static void drawWrappedCentered(TTF_Font *font,int centerX,int y,int maxWidth,int lineHeight,
                                int maxLines,const char *text,SDL_Color color) {
  if(!text||!*text) return;
  std::string input=text,line; int drawn=0;
  auto emit=[&](const std::string &value){
    if(drawn<maxLines){ drawTextC(font,centerX,y+drawn*lineHeight,value.c_str(),color); drawn++; }
  };
  size_t index=0;
  while(index<input.size()&&drawn<maxLines){
    size_t end=index; while(end<input.size()&&input[end]!=' '&&input[end]!='\n') end++;
    std::string word=input.substr(index,end-index);
    std::string candidate=line.empty()?word:line+" "+word;
    if(textW(font,candidate.c_str())>maxWidth&&!line.empty()){ emit(line); line=word; }
    else line=std::move(candidate);
    if(end<input.size()&&input[end]=='\n'){ emit(line); line.clear(); }
    index=end+1;
  }
  if(!line.empty()&&drawn<maxLines) emit(line);
}

static SDL_Rect libraryEmptyActionRect(){ return {SW/2-148,SH/2+82,296,48}; }

static void drawLibraryEmpty(){
  if(!g_libraryEmptyShown&&(!g_libraryScan.finalized)) return;
  g_libraryEmptyShown=true;
  const char *title=g_libraryView==LibraryView::Recent?"Nothing played yet":
      g_libraryView==LibraryView::Favorites?"No favorites yet":"No games found";
  const char *description=g_libraryView==LibraryView::Recent?"Games you launch appear here, most recent first.":
      g_libraryView==LibraryView::Favorites?"Mark games as favorites from their game menu.":
      "Install Vita games from Library & storage in Settings.";
  drawTextC(g_font_big,SW/2,SH/2-80,tr(title),COL_TXT);
  drawWrappedCentered(g_font_sm,SW/2,SH/2-22,SW-240,30,2,tr(description),COL_DIM);
  const SDL_Rect action=libraryEmptyActionRect();
  roundedPanel(action.x,action.y,action.w,action.h,COL_FOCUS,g_libraryHeaderFocused?COL_DIM:COL_SEL,12);
  drawTextC(g_font_sm,SW/2,action.y+(action.h-fontHeight(g_font_sm))/2,
            tr(g_libraryView==LibraryView::All?"Settings":"All games"),COL_TXT);
}

static void renderGrid(int selection,int top){
  g_cover_budget=COVER_REQUEST_BUDGET;
  Game *selected=visibleGame(selection);
  g_backgroundTarget=selected?selected->key:std::string{};
  clearUiBackground();
  if(g_launcherTheme==LauncherTheme::Classic){
    for(int direction:{-1,1}) if(Game *neighbor=visibleGame(selection+direction))
      queueCoverDecode(*neighbor,false,true);
  }
  if(selected) ensureCover(*selected,true);
  const GLay layout=gridLayout();
  const int count=(int)g_visibleGames.size(),per=layout.cols*layout.rows;
  if(count) g_libraryEmptyShown=false;
  const int page=count?selection/per:0;
  drawLibraryHeader();
  if(count&&g_libraryView==LibraryView::Recent){
    const RecentLayout recent=recentLayout();
    const float target=(float)selection;
    if(g_recentPosition<0||!g_uiAnimations) g_recentPosition=target;
    else g_recentPosition+=(target-g_recentPosition)*0.24f;
    if(std::fabs(target-g_recentPosition)<0.005f) g_recentPosition=target;
    else g_redrawUntil=SDL_GetTicks()+100;
    const SDL_Rect clip{0,recent.y-8,SW,recent.focusedWidth*3/2+16};
    SDL_RenderSetClipRect(g_ren,&clip);
    for(int index=std::max(0,(int)std::floor(g_recentPosition)-1);index<std::min(count,(int)std::ceil(g_recentPosition)+6);index++)
      if(index!=selection) drawLibraryCover(*visibleGame(index),recentCoverRect(index,recent),false);
    const SDL_Rect focused=recentCoverRect(selection,recent);
    drawLibraryCover(*selected,focused,!g_libraryHeaderFocused);
    SDL_RenderSetClipRect(g_ren,nullptr);
    const int titleX=g_launcherPortrait?40:focused.x+focused.w+16;
    drawScrollTextL(g_font,titleX,recent.titleY,SW-40-titleX,selected->title.c_str(),COL_TXT);
  } else if(count){
    const int rowStride=layout.chh+(layout.titleH?layout.titleH+8:0)+layout.gapy;
    for(int row=0;row<layout.rows;row++) for(int column=0;column<layout.cols;column++){
      const int index=(top+row)*layout.cols+column;
      if(index>=count) continue;
      Game &game=*visibleGame(index);
      const SDL_Rect rect{layout.x0+column*(layout.cw+layout.gapx),layout.y0+row*rowStride,layout.cw,layout.chh};
      const bool current=index==selection&&!g_libraryHeaderFocused;
      drawLibraryCover(game,rect,current);
      if(g_showGameTitles) drawTitleCell(rect.x+rect.w/2,rect.w,rect.y+rect.h+6,game.title,current,current?COL_VAL:COL_DIM);
    }
    const int prefetchStart=(page+1)*per;
    for(int index=prefetchStart;index<std::min(count,prefetchStart+per);index++) ensureCover(*visibleGame(index));
  } else drawLibraryEmpty();
  drawUpdateNotification();
  if(g_libraryHeaderFocused){
    FootItem hints[]={{"A",g_libraryHeaderSelection==libraryTabCount()?"Settings":"Open"},{"B","Back"}};
    drawFooterHints(hints,2,SH-50);
  } else {
    if(count){
      const auto hints=libraryFooter();
      drawFooterHints(hints.data(),(int)hints.size(),SH-50);
    } else {
      FootItem hints[]={{"A",g_libraryView==LibraryView::All?"Settings":"All games"},{"B","Quit"}};
      drawFooterHints(hints,2,SH-50);
    }
  }
  drawFadeIn();
#ifdef __SWITCH2__
  drawJoyConMouseCursor();
#endif
  SDL_RenderPresent(g_ren);
}





static int gridNav(int sel,int dx,int dy,int cols,int rows,int n){
  if(n<=0) return 0;
  int per=cols*rows, page=sel/per, pos=sel%per, cr=pos/cols, cc=pos%cols;
  auto clamp=[&](int i){ return i>=n? n-1 : (i<0?0:i); };
  if(dx>0){ // right: next cell, or turn to the next page (same row, first col)
    if(cc<cols-1 && page*per+cr*cols+cc+1 < n) return page*per+cr*cols+cc+1;
    if((page+1)*per < n) return clamp((page+1)*per + cr*cols);
    return sel;
  }
  if(dx<0){ // left: prev cell, or previous page (same row, last col)
    if(cc>0) return sel-1;
    if(page>0) return clamp((page-1)*per + cr*cols + (cols-1));
    return sel;
  }
  if(dy>0){ // down: within the page only (no page change on the vertical edges)
    if(cr<rows-1 && page*per+(cr+1)*cols+cc < n) return page*per+(cr+1)*cols+cc;
    return sel;
  }
  if(dy<0){ // up: within the page only
    if(cr>0) return sel-cols;
    return sel;
  }
  return sel;
}

// Jump a whole page (L/R shoulders), keeping the cell position.
static int gridPage(int sel,int dir,int cols,int rows,int n){
  if(n<=0) return 0;
  int per=cols*rows, pos=sel%per, maxpage=(n-1)/per;
  int np=sel/per + dir; if(np<0) np=0; if(np>maxpage) np=maxpage;
  int i=np*per+pos; return i>=n? n-1 : i;
}

// ---------------------------------------------------------------------------
// Self-contained release: the emulator is bundled inside the launcher's RomFS.
// It is copied lazily when a game or installer is launched so opening the
// library never waits for a large first-boot extraction.
// `detail` is a second, smaller line for the thing being worked on (a file name,
// which is routinely far wider than the screen). It is ellipsised to the bar
// width instead of running off both edges, and the cancel hint uses the launcher's
// glyph footer rather than being spliced into the text.
static void drawSetupProgress(int pct, const char *msg, const char *detail, bool cancellable) {
  clearUiBackground();
  const int bw = SW * 2 / 3, bx = (SW - bw) / 2, bh = 36;
  const bool hasDetail = detail && *detail;
  const int by = SH / 2 + (hasDetail ? 56 : 40);
  glassPanel(bx-40,SH/2-208,bw+80,400);
  if (g_logo) { int s = 140; SDL_Rect ld = {(SW - s) / 2, SH / 2 - 180, s, s}; SDL_RenderCopy(g_ren, g_logo, nullptr, &ld); }
  drawTextC(g_font, SW / 2, SH / 2 - 14, fittedText(g_font, msg ? msg : "", bw).c_str(), COL_TXT);
  if (hasDetail)
    drawTextC(g_font_sm, SW / 2, SH / 2 + 22, fittedText(g_font_sm, detail, bw).c_str(), COL_DIM);
  drawProgressBar(bx,by,bw,bh,pct/100.0);
  char t[16]; snprintf(t, sizeof(t), "%d%%", pct);
  drawTextC(g_font_sm, SW / 2, by + bh + 14, t, COL_DIM);
  if (cancellable) {
    FootItem footer[] = { {"B","Cancel"} };
    drawFooterHints(footer, 1, SH - 26);
  }
  presentUi();
}

// ---------------------------------------------------------------------------
// Firmware setup: graphical download of the three PS Vita firmware PUPs, then
// hand off to the emulator installer (Vita3K.nro --install) via g_pendingInstall.
// ---------------------------------------------------------------------------
// firmware_download_all() progress hook: repaint the full-screen setup progress
// as the transfer ticks (drain input so the applet stays responsive). Shows the
// live speed and downloaded/total size the downloader now reports.
static void fwProgressCb(int idx, int total, int pct, const char *label,
                         double mbps, long long dlnow, long long dltotal) {
  if (!beginUiFrame()) return;
  SDL_Event e; while (pollUiEvent(e)) { /* discard: keep the queue drained */ }
  const double dlMB = (double)dlnow / (1024.0 * 1024.0);
  char msg[220];
  if (dltotal > 0) {
    const double totMB = (double)dltotal / (1024.0 * 1024.0);
    snprintf(msg, sizeof(msg), "%s  (%d/%d)    %.0f / %.0f MB    %.1f MB/s", label, idx, total, dlMB, totMB, mbps);
  } else {
    snprintf(msg, sizeof(msg), "%s  (%d/%d)    %.0f MB    %.1f MB/s", label, idx, total, dlMB, mbps);
  }
  drawSetupProgress(pct, msg);
}

// Firmware setup screen: shows install status + three actions -- "Download &
// install" (fetch the 3 PUPs), the full file manager, and "Install staged
// files" for PUPs already copied into install/. All end at the same chainload via g_pendingInstall; the
// actual crypto install runs in the emulator. Reachable from Settings and the
// first-start prompt; returns when the user backs out or an install starts.
static void firmwareSetupFlow() {
  bool installed = firmware_is_installed();
  const int cy = topBarH()+58;
  const int bw = SW * 2 / 3, bh = 64, bx = (SW - bw) / 2;
  const int by0 = cy + 168;              // "Download & install" button
  const int by1 = by0 + bh + 14;         // "Import from storage" button
  const int by2 = by1 + bh + 14;         // "Install staged files" button
  int sel = 0;
  beginScreenFx();

  // Fetch all 3 PUPs, then hand off to the emulator installer. Returns true when
  // the flow should return to the caller (install pending), false to stay open.
  auto doDownload = [&]() -> bool {
    if(!g_networkReady){
      modalMessageStatic("Network unavailable",{"Firmware download needs an initialized network connection.",
        "Use Library & storage > File manager instead."});beginScreenFx();return false;
    }
    appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad);
    int rc = firmware_download_all(fwProgressCb);
    appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
    if(rc==0){
      toastStatic("Firmware downloaded - installing...");
      g_pendingInstall = true;           // main() chainloads Vita3K.nro --install
      return true;
    }
    const char *failure = rc==1?"Could not download the pre-install firmware.":
      rc==2?"Could not download the system firmware.":
      rc==3?"Could not download the firmware system data.":"Could not download a firmware file.";
    modalMessage("Firmware download failed", {
      uiText(failure),
      "",
      uiText("Make sure the console is online and DNS is reachable."),
      uiText("Try again, or copy the PUP files from SD, USB, or SMB instead.") });
    installed = firmware_is_installed();
    beginScreenFx();
    return false;
  };
  auto doImport = [&]() -> bool {
    const bool ready=runFileManager();
    installed=firmware_is_installed();
    beginScreenFx();
    return ready;
  };
  // Skip the download: verify the 3 PUPs are already in install/, then chainload
  // the same emulator installer. If any are missing, tell the user what to copy.
  auto doLocal = [&]() -> bool {
    std::vector<std::string> missing;
    if(firmware_local_files_present(&missing)){
      toastStatic("Installing firmware from local files...");
      g_pendingInstall = true;           // main() chainloads Vita3K.nro --install
      return true;
    }
    std::vector<std::string> lines = {
      "Copy the PS Vita firmware PUP files into:",
      "sdmc:/switch/vita3k/install/",
      "",
      "Missing or invalid:" };
    for(auto &m : missing) lines.push_back("   " + m);
    modalMessage("Firmware files not found", lines);
    beginScreenFx();
    return false;
  };

  for (;;) {
    if (!beginUiFrame()) return;
    SDL_Event e;
    navRepeat();
    while (pollUiEvent(e)) {
      pumpStick(e);
      { int tx=0,ty=0; TouchKind tk=touchFeed(e,&tx,&ty);
        if(tk==TOUCH_TAP){
          if(ty>=SH-40){ return; }                                   // bottom band = back
          if(tx>=bx && tx<bx+bw && ty>=by0 && ty<by0+bh){ sel=0; if(doDownload()) return; continue; }
          if(tx>=bx && tx<bx+bw && ty>=by1 && ty<by1+bh){ sel=1; if(doImport())   return; continue; }
          if(tx>=bx && tx<bx+bw && ty>=by2 && ty<by2+bh){ sel=2; if(doLocal())    return; continue; }
          continue;
        }
      }
      if(e.type!=SDL_CONTROLLERBUTTONDOWN) continue;
      switch(e.cbutton.button){
        case SDL_CONTROLLER_BUTTON_DPAD_UP:
          sel=(sel+2)%3;break;
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN: sel=(sel+1)%3;break;
        case BTN_CONFIRM:
          if(sel==0){ if(doDownload()) return; }
          else if(sel==1){if(doImport())return;}
          else {if(doLocal())return;}
          break;
        case BTN_CANCEL: return;
      }
    }
    clearUiBackground();
    drawLocalizedHeader("Firmware setup", nullptr);
    glassPanel(bx-24,cy-22,bw+48,154);
    SDL_Color sc = installed ? (SDL_Color){120,215,130,255} : (SDL_Color){240,160,95,255};
    char st[96]; snprintf(st,sizeof(st),"Firmware: %s", installed?"Installed":"Not installed");
    drawTextC(g_font_big, SW/2, cy, st, sc);
    drawTextC(g_font_sm, SW/2, cy+58, "The PS Vita firmware provides system fonts, video", COL_DIM);
    drawTextC(g_font_sm, SW/2, cy+84, "playback and the on-screen dialogs games rely on.", COL_DIM);
    { bool cur=sel==0;
      drawButtonPanel(bx,by0,bw,bh,cur);
      drawTextC(g_font, SW/2, by0+(bh-fontHeight(g_font))/2, "Download & install firmware  (~350 MB)", cur?COL_VAL:COL_TXT); }
    { bool cur=sel==1;
      drawButtonPanel(bx,by1,bw,bh,cur);
      drawTextC(g_font, SW/2, by1+(bh-fontHeight(g_font))/2, "Open file manager for PUP files", cur?COL_VAL:COL_TXT); }
    { bool cur=sel==2;
      drawButtonPanel(bx,by2,bw,bh,cur);
      drawTextC(g_font, SW/2, by2+(bh-fontHeight(g_font))/2, "Install staged PUP files", cur?COL_VAL:COL_TXT); }
    FootItem footer[]={{"A","Select"},{"B","Back"}};
    drawFooterHints(footer,2,SH-26);
    drawFadeIn();
    presentUi();
    waitForNextFrame();
  }
}

// Extract the bundled emulator to the SD so it can be chainloaded (the Switch can't chainload a
// file embedded in another .nro's romfs). Runs once; skipped by a build stamp on later launches.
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
  static char buf[1 << 16]; size_t n; bool ok = true; long long written = 0; int lastPct = -1;
  const std::string progressText=uiText("Preparing Vita3K...");
  Sha256Context hashContext;
  sha256ContextCreate(&hashContext);
  appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad);
  while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
    if (fwrite(buf, 1, n, out) != n) { ok = false; break; }
    sha256ContextUpdate(&hashContext,buf,n);
    written += (long long)n;
    int pct = (int)((unsigned __int128)written * 100 / sourceStat.st_size);
    if (pct != lastPct) {
      if(g_directForwarderBoot){
        if(!appletMainLoop()){ok=false;break;}
      }else{
        if(!beginUiFrame()){ ok=false; break; }
        SDL_Event event; while(pollUiEvent(event)) {}
        if(g_exitRequested){ ok=false; break; }
        drawSetupProgress(pct, progressText.c_str());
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
  // Import jobs and browser directory handles have unwound before cleanup.
  // Retire SMB/USB while sockets are still alive, then tear networking down last.
  Vita3KLauncher::Storage::Shutdown();
  g_usbReady.store(false,std::memory_order_release);
  for(auto &game:g_games)releaseGameArtwork(game);
  clearTextCaches();
  for (int i=1;i<4;i++) {
    if (g_flag[i]) SDL_DestroyTexture(g_flag[i]);
    g_flag[i]=nullptr;
  }
  destroyGlyphs();
  if (g_logo) SDL_DestroyTexture(g_logo);
  if (g_glowTexture) SDL_DestroyTexture(g_glowTexture);
  if (g_roundTexture) SDL_DestroyTexture(g_roundTexture);
  g_logo=nullptr; g_glowTexture=nullptr; g_roundTexture=nullptr;

  if(g_ren) SDL_SetRenderTarget(g_ren,nullptr);
  if(g_uiTarget) SDL_DestroyTexture(g_uiTarget);
  g_uiTarget=nullptr;

  if (g_font) TTF_CloseFont(g_font);
  if (g_font_sm) TTF_CloseFont(g_font_sm);
  if (g_font_big) TTF_CloseFont(g_font_big);
  if (g_font_caption) TTF_CloseFont(g_font_caption);
  if (g_font_hint) TTF_CloseFont(g_font_hint);
  g_font=g_font_sm=g_font_big=g_font_caption=g_font_hint=nullptr;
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
  if (g_griddbReady) griddb_global_exit();
  g_griddbReady=false;
  if(g_networkReady){ curl_global_cleanup(); socketExit(); }
  g_networkReady=false;
  if (g_romfsReady) romfsExit();
  g_romfsReady=false;
}

static int startupFailure(const char *message) {
  if (g_sdlReady) SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR,"Vita3K Launcher",message,g_win);
  cleanupLauncher();
  return 0;
}

static int earlyStartupFailure(const char *message,Result result){
  consoleInit(nullptr);
  printf("Vita3K-nx - early startup failure\n\n%s\n\n",message);
  printf("Result: 0x%08X (module %u, description %u)\n\n",result,R_MODULE(result),R_DESCRIPTION(result));
  printf("Press A to exit.");consoleUpdate(nullptr);
  PadState failurePad;padConfigureInput(1,HidNpadStyleSet_NpadStandard);padInitializeDefault(&failurePad);
  while(appletMainLoop()){
    padUpdate(&failurePad);
    if(padGetButtonsDown(&failurePad)&HidNpadButton_A)break;
    svcSleepThread(16000000ULL);
  }
  consoleExit(nullptr);
  return 0;
}


static bool isAppletMode(){
#ifdef __SWITCH2__
  return false; // (its only use is offering a HOME forwarder)
#else
  const AppletType type=appletGetAppletType();
  return type!=AppletType_Application&&type!=AppletType_SystemApplication;
#endif
}

static void runAppletInstaller(){
  enum class State{Ready,Installing,Installed,Failed};
  State state=State::Ready;std::string error,workerError;bool workerOk=false;
  std::atomic_bool complete{false};std::thread worker;
  auto finishWorker=[&]{if(worker.joinable())worker.join();};
  auto install=[&]{
    if(state==State::Installing)return;
    finishWorker();complete.store(false,std::memory_order_release);error.clear();state=State::Installing;
    worker=std::thread([&]{char message[512]{};workerOk=forwarder_create_launcher("romfs:/logo.png",message,sizeof(message));
      workerError=workerOk?std::string{}:(message[0]?message:"Unknown installation error");
      complete.store(true,std::memory_order_release);
      SDL_Event wake{};wake.type=USB_STATUS_EVENT;SDL_PushEvent(&wake);});
  };
  beginScreenFx();
  while(beginUiFrame()){
    if(complete.exchange(false,std::memory_order_acq_rel)){finishWorker();error=std::move(workerError);state=workerOk?State::Installed:State::Failed;}
    const int panelWidth=std::min(980,SW-120),panelHeight=std::min(450,SH-150);
    const int panelX=(SW-panelWidth)/2,panelY=(SH-panelHeight)/2+20;
    const int buttonWidth=std::min(700,panelWidth-100),buttonHeight=86;
    const int buttonX=(SW-buttonWidth)/2,buttonY=panelY+panelHeight-buttonHeight-(55);
    SDL_Event event;while(pollUiEvent(event)){pumpStick(event);int x=0,y=0;const TouchKind touch=touchFeed(event,&x,&y);
      if(touch==TOUCH_TAP&&x>=buttonX&&x<buttonX+buttonWidth&&y>=buttonY&&y<buttonY+buttonHeight&&state!=State::Installing&&state!=State::Installed)install();
      if(event.type==SDL_CONTROLLERBUTTONDOWN){
        if(event.cbutton.button==BTN_CONFIRM&&state==State::Installed){finishWorker();return;}
        else if(event.cbutton.button==BTN_CONFIRM&&state!=State::Installing)install();
        else if(event.cbutton.button==BTN_CANCEL&&state!=State::Installing){finishWorker();return;}
      }}
    clearUiBackground();drawLocalizedHeader("Applet mode installer",nullptr);glassPanel(panelX,panelY,panelWidth,panelHeight);
    const int textWidth=panelWidth-(100),lineHeight=32;
    std::vector<std::string> messages;
    auto localized=[](const char *source){return std::string(LauncherLocalization::Translate(source));};
    if(state==State::Installed)messages={localized("Installed on the HOME Menu."),"You can close this installer and launch Vita3K from HOME."};
    else if(state==State::Failed)messages={localized("Installation failed"),error};
    else if(state==State::Installing)messages={localized("Installing HOME Menu shortcut..."),"Please wait while the shortcut is committed safely."};
    else messages={localized("Vita3K is running in applet mode."),localized("Applet mode has limited memory and is not suitable for emulation."),localized("Install a HOME Menu shortcut to use full memory and normal performance.")};
    int textY=panelY+42;
    for(const std::string &message:messages){const auto lines=wrapTextLines(g_font,message,textWidth);
      for(const std::string &line:lines){drawTextC(g_font,SW/2,textY,line.c_str(),state==State::Failed?SDL_Color{255,155,155,255}:COL_TXT);textY+=lineHeight;}textY+=12;}
    const bool installed=state==State::Installed,failed=state==State::Failed;
    roundedPanel(buttonX,buttonY,buttonWidth,buttonHeight,
      installed?SDL_Color{30,92,58,255}:failed?SDL_Color{105,48,48,255}:COL_FOCUS,
      installed?SDL_Color{100,225,145,255}:failed?SDL_Color{235,125,125,255}:COL_SEL,6);
    const char *button=installed?"Installed":state==State::Installing?"Installing HOME Menu shortcut...":failed?"Try again":"Install to HOME Menu";
    TTF_Font *buttonFont=textW(g_font_big,LauncherLocalization::Translate(button).data())<=buttonWidth-48?g_font_big:g_font;
    drawTextC(buttonFont,SW/2,buttonY+(buttonHeight-fontHeight(buttonFont))/2,LauncherLocalization::Translate(button).data(),COL_VAL);
    if(state==State::Installed){FootItem footer[]={{"A","Exit"}};drawFooterHints(footer,1,SH-26);}
    else if(state!=State::Installing){FootItem footer[]={{"A",failed?"Try again":"Install"},{"B","Exit"}};drawFooterHints(footer,2,SH-26);}
    drawFadeIn();presentUi();waitForNextFrame();
  }
  finishWorker();
}

int main(int argc, char **argv){
#ifdef __SWITCH2__
  nx2DisplayInit();
#endif
  std::string positionalForwarderArgument,directGameArgument;
  if(argc>=2&&argv[1]&&argv[1][0]&&argv[1][0]!='-')
    positionalForwarderArgument=argv[1];
  for(int index=1;index+1<argc;index++) if(!strcmp(argv[index],"-g")){
    directGameArgument=argv[index+1];
    break;
  }
  g_directForwarderBoot=!positionalForwarderArgument.empty()||!directGameArgument.empty();

  // Remember where this launcher was actually launched from, so HOME forwarders chainload the
  // real launcher location instead of a hardcoded path.
  extern std::string g_forwarderSelfPath;
  if(argc>=1 && argv[0] && argv[0][0]) g_forwarderSelfPath=argv[0];
  g_launcherNroPath=LauncherUpdate_ResolveLauncherPath(g_forwarderSelfPath);
  std::string updateRecoveryError;
  const bool updateRecoveryOk=LauncherUpdate_RecoverInstallation(g_launcherNroPath,updateRecoveryError);
  const Result romfsResult=romfsInit();
  if(R_FAILED(romfsResult)) return earlyStartupFailure("Could not mount the embedded launcher RomFS.",romfsResult);
  g_romfsReady=true;
  struct stat launcherStat{};
  recoverAtomicFile(LAUNCHER_INI);
  const bool firstRun=stat(LAUNCHER_INI,&launcherStat)!=0;
  storeLoad(g_global,LAUNCHER_INI);
  LauncherLocalization::SetLanguage(storeGet(g_global,"Wrapper/Language","system"));
  SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS,"1");
  SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY,"linear");
  if(SDL_Init(SDL_INIT_VIDEO|SDL_INIT_GAMECONTROLLER|SDL_INIT_AUDIO)!=0){ return startupFailure("SDL initialization failed."); }
  g_sdlReady=true;
  // Opening audio before applet focus can stall audren and hang SDL_CloseAudioDevice.
  for(int i=0;i<200&&appletGetFocusState()!=AppletFocusState_InFocus;i++){
    if(!appletMainLoop())break;
    svcSleepThread(10000000ULL);
  }
  uiAudioInit();
  if(TTF_Init()!=0) return startupFailure("Font initialization failed.");
  g_ttfReady=true;
  const int imageFlags=IMG_INIT_PNG|IMG_INIT_JPG;
  if((IMG_Init(imageFlags)&imageFlags)!=imageFlags) return startupFailure("Image initialization failed.");
  g_imgReady=true;
  if(appletGetOperationMode()==AppletOperationMode_Console){ SW=1920; SH=1080; }
  g_win=SDL_CreateWindow("Vita3K",0,0,SW,SH,SDL_WINDOW_FULLSCREEN);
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
  { SDL_Surface *ls=IMG_Load("romfs:/logo.png"); if(ls){ g_logo=SDL_CreateTextureFromSurface(g_ren,ls); SDL_FreeSurface(ls); } }
  makeFlags();   // region-flag badges (rendered once, reused per game)

  for(int i=0;i<SDL_NumJoysticks();i++) if(SDL_IsGameController(i)){ openController(i); break; }

  if(R_FAILED(plInitialize(PlServiceType_User))) return startupFailure("System font service initialization failed.");
  g_plReady=true;
  if(!loadUiFonts()) return startupFailure("Could not load the system font.");
  if(isAppletMode()){
    applyLauncherAppearance();runAppletInstaller();cleanupLauncher();return 0;
  }
  if(R_SUCCEEDED(socketInitializeDefault())){
    if(curl_global_init(CURL_GLOBAL_ALL)==CURLE_OK) g_networkReady=true;
    else socketExit();
  }
  g_griddbReady=g_networkReady&&griddb_global_init();
  Vita3KLauncher::Storage::SetUsbStatusCallback(storageStatusWake,nullptr);
  LauncherUpdate_SetWakeCallback(storageStatusWake,nullptr);

  // First-launch bootstrap: create and validate the SD folder skeleton.
  const char *directories[]={
    "sdmc:/switch",DATA_DIR,COVERS_DIR,GAMECFG_DIR,
    "sdmc:/switch/vita3k/vita","sdmc:/switch/vita3k/vita/ux0",APP_DIR,
    CACHE_DIR,INSTALL_DIR,EMU_HOST_DIR
  };
  for(const char *directory:directories)
    if(!ensureDirectory(directory)) return startupFailure("Could not create the Vita3K data directories.");
  shareLsfgDll();
  compatdb_load(CACHE_DIR);
  std::string importRecoveryError;
  const bool importRecoveryOk=recoverInterruptedImports(importRecoveryError);

  storeLoad(g_titles, TITLES_INI);
  storeLoad(g_recent, RECENT_INI);
  if (firstRun) {
    // Seed a fresh launcher.ini with defaults + a blank SteamGridDB key line.
    // First launch only - never rewrite an existing config (would clobber a set key).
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
    commitAll();                        // write every managed setting at its default
    storeSave(g_global, LAUNCHER_INI);  // create launcher.ini immediately
  } else {
    bool changed=false;
    if(storeHas(g_global,"Wrapper/LauncherPortrait")&&!storeHas(g_global,"Wrapper/LauncherRotation")){
      storeSet(g_global,"Wrapper/LauncherRotation",!strcmp(storeGet(g_global,"Wrapper/LauncherPortrait","false"),"true")?"1":"0");
      storeRemove(g_global,"Wrapper/LauncherPortrait");changed=true;
    }
    // Migrate the old one-off SMB fields into the reusable Library & storage
    // share list, then remove them from the Launcher settings namespace.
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
  if(LauncherLocalization::FindLanguage(storeGet(g_global,"Wrapper/Language","system"))<0)
    storeSet(g_global,"Wrapper/Language","system");
  LauncherLocalization::SetLanguage(storeGet(g_global,"Wrapper/Language","system"));
  applyLauncherAppearance();
  uiAudioSetEnabled(strcmp(storeGet(g_global,"Wrapper/UiSounds","true"),"false")!=0);
  FrontendRequest frontendRequest=consumeFrontendRequest();
  if(frontendRequest.present){
    positionalForwarderArgument.clear();
    directGameArgument.clear();
    g_directForwarderBoot=false;
  }
  std::string directGameKey;
  if(!directGameArgument.empty()) directGameKey=forwarderTitleId(directGameArgument);
  else if(!positionalForwarderArgument.empty()) directGameKey=forwarderTitleId(positionalForwarderArgument);
  const bool directGameRequested=!directGameArgument.empty()||!positionalForwarderArgument.empty();
  if(directGameRequested&&directGameKey.empty()){
    modalMessageStatic("Game not found",{
      "The shortcut does not point to an installed Vita title.",
      "Reinstall the game or recreate the HOME shortcut."});
    cleanupLauncher();
    return 1;
  }
  if(!directGameRequested){
    startCoverDecodeWorker();
    startStorageWorker();
  }
  if(!updateRecoveryOk) modalMessage("Update recovery failed",{updateRecoveryError,uiText("The installed launcher was left unchanged where possible.")});
  if(!importRecoveryOk) modalMessage("Import recovery failed",{importRecoveryError,uiText("No new installer job was started.")});
  loadLibraryOrganization();
  if(!directGameRequested) startGameScan();

  int sel=0, top=0, rows=1;
  bool keepLibrarySelection=false;
  bool running=true, launch=false;
  std::string launchKey;   // key of the game being launched (== title id; per-game cfg)
  std::string launchTid;   // Vita title id, passed to the emulator as "-r <TITLEID>"

  if(!directGameKey.empty()){
    recordPlayed(directGameKey);
    launchKey=directGameKey;
    launchTid=directGameKey;
    launch=true;
    running=false;
  }
  if(!launch&&g_griddbReady&&strcmp(storeGet(g_global,"Wrapper/CheckUpdatesOnStartup","true"),"false")!=0)
    LauncherUpdate_StartCheck(installedReleaseTag());


#ifndef __SWITCH2__
  // Shown once, after an update or a new install.
  if(!launch && strcmp(storeGet(g_global,"Wrapper/VistaOfferShown","0"),"1")!=0){
    storeSet(g_global,"Wrapper/VistaOfferShown","1"); storeSave(g_global,LAUNCHER_INI);
    vistaOffer();
  }
#endif

  // First-start firmware nudge (once): games need the PS Vita firmware for fonts,
  // video and dialogs. Skipped on a forwarder headless boot (launch already set).
  if(!launch && !firmware_is_installed() && strcmp(storeGet(g_global,"Wrapper/FwPromptShown","0"),"1")!=0){
    storeSet(g_global,"Wrapper/FwPromptShown","1"); storeSave(g_global,LAUNCHER_INI);   // nag only once
    if(confirmBoxStatic("PS Vita firmware not installed", {
          "Vita games need the PS Vita firmware installed for",
          "fonts, video playback and system dialogs to work.",
          "",
          "Set it up now?  (downloads ~350 MB)" })){
      firmwareSetupFlow();
      if(g_pendingInstall) running=false;   // download done -> skip the grid, chainload Vita3K --install
    }
  }

  auto selectGame=[&](Game &game){
    recordPlayed(game.key);launchKey=game.key;launchTid=game.title_id;launch=true;running=false;
  };
  auto changeLibraryTab=[&](int tab){
    selectLibraryTab(tab,sel);keepLibrarySelection=true;top=0;
  };
  auto openLibrarySettings=[&](){
    const std::string key=visibleGame(sel)?visibleGame(sel)->key:std::string{};
    g_active=&g_global;runSettingsRoot(g_pad,nullptr);storeSave(g_global,LAUNCHER_INI);
    if(g_updateInstallExitRequested||g_pendingInstall){running=false;return;}
    if(g_rescanAfterSettings){startGameScan();sel=top=0;keepLibrarySelection=false;g_rescanAfterSettings=false;}
    else {applySort();sel=visibleIndexForKey(key);}
    g_recentPosition=-1;beginScreenFx();
  };
  auto activateLibraryEmpty=[&](){
    if(g_libraryView==LibraryView::All)openLibrarySettings();else changeLibraryTab(1);
    g_libraryHeaderFocused=false;g_recentPosition=-1;beginScreenFx();
  };
  auto activateLibraryHeader=[&](int item){
    if(item<libraryTabCount()){changeLibraryTab(item);g_libraryHeaderFocused=false;}
    else openLibrarySettings();
  };
  auto pageLibrary=[&](int direction){
    const GLay layout=gridLayout();const int count=(int)g_visibleGames.size();
    if(g_libraryView==LibraryView::Recent&&count)sel=std::clamp(sel+direction*layout.cols,0,count-1);
    else sel=gridPage(sel,direction,layout.cols,layout.rows,count);
    keepLibrarySelection=true;g_libraryHeaderFocused=false;
  };
  while(running&&beginUiFrame()){
    if(!g_libraryScan.finalized){
      const std::string selected=keepLibrarySelection&&visibleGame(sel)?visibleGame(sel)->key:std::string{};
      pumpGameScan();sel=selected.empty()?0:visibleIndexForKey(selected);
    }
    SDL_Event event;navRepeat();
    while(running&&pollUiEvent(event)){
      pumpStick(event);
      const GLay layout=gridLayout();const int cols=layout.cols;rows=layout.rows;
      const int count=(int)g_visibleGames.size();sel=count?std::clamp(sel,0,count-1):0;
      top=count?(sel/(cols*rows))*rows:0;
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
        const int step=(touch==TOUCH_SCROLL_UP?1:-1)*g_touchScrollSteps;
        if(count)sel=std::clamp(sel+step*(g_libraryView==LibraryView::Recent?1:cols),0,count-1);
        g_libraryHeaderFocused=false;keepLibrarySelection=true;continue;
      }
      if(touch==TOUCH_TAP){
        keepLibrarySelection=true;const int header=libraryHeaderHit(tx,ty);
        if(header>=0){activateLibraryHeader(header);continue;}
        const SDL_Point point{tx,ty};const SDL_Rect emptyAction=libraryEmptyActionRect();
        if(!count&&SDL_PointInRect(&point,&emptyAction)){activateLibraryEmpty();continue;}
        const int hit=gridHitTest(tx,ty,top,sel);
        if(hit>=0){
          if(hit==sel&&!g_libraryHeaderFocused)selectGame(*visibleGame(sel));else sel=hit;
          g_libraryHeaderFocused=false;
        }
        continue;
      }
      if(event.type!=SDL_CONTROLLERBUTTONDOWN)continue;
      keepLibrarySelection=true;
      switch(event.cbutton.button){
        case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:{
          const int direction=event.cbutton.button==SDL_CONTROLLER_BUTTON_DPAD_LEFT?-1:1;
          if(g_libraryHeaderFocused)g_libraryHeaderSelection=(g_libraryHeaderSelection+direction+libraryTabCount()+1)%(libraryTabCount()+1);
          else if(g_libraryView==LibraryView::Recent&&count)sel=std::clamp(sel+direction,0,count-1);
          else sel=gridNav(sel,direction,0,cols,rows,count);
          break;
        }
        case SDL_CONTROLLER_BUTTON_DPAD_UP:
          if(!g_libraryHeaderFocused&&(!count||g_libraryView==LibraryView::Recent||sel%(cols*rows)<cols)){
            g_libraryHeaderFocused=true;g_libraryHeaderSelection=libraryTabIndex();
          }else if(!g_libraryHeaderFocused)sel=gridNav(sel,0,-1,cols,rows,count);
          break;
        case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
          if(g_libraryHeaderFocused)g_libraryHeaderFocused=false;else sel=gridNav(sel,0,1,cols,rows,count);
          break;
        case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:changeLibraryTab((libraryTabIndex()+libraryTabCount()-1)%libraryTabCount());break;
        case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:changeLibraryTab((libraryTabIndex()+1)%libraryTabCount());break;
        case BTN_CONFIRM:
          if(g_libraryHeaderFocused)activateLibraryHeader(g_libraryHeaderSelection);
          else if(count)selectGame(*visibleGame(sel));else activateLibraryEmpty();
          break;
        case SDL_CONTROLLER_BUTTON_X:
          if(!g_libraryHeaderFocused)if(Game *game=visibleGame(sel)){
            const std::string key=game->key;const int result=perGameMenu(*game,g_pad);
            if(result==1)selectGame(*game);
            else if(result==2){startGameScan();sel=top=0;keepLibrarySelection=false;}
            else {applySort();sel=visibleIndexForKey(key);}
            g_recentPosition=-1;beginScreenFx();
          }
          break;
#ifdef __SWITCH2__
        case SDL_CONTROLLER_BUTTON_BACK:
          // Minus: the highlighted game with another Nintendo Switch or Switch 2 console playing it too
          if(!g_libraryHeaderFocused)if(Game *game=visibleGame(sel)){
            if(confirmBox("GameShare",{game->title,uiText("Play this game with another Nintendo Switch or Nintendo Switch 2 console?"),
                                       "",uiText("kaiHEN must be running in a game that supports GameShare.")})){
              g_gameShareRequested=true;
              selectGame(*game);
            }
            beginScreenFx();
          }
          break;
#endif
        case BTN_CANCEL:
          if(g_libraryHeaderFocused)g_libraryHeaderFocused=false;
          else if(confirmBox("Exit Vita3K?",{uiText("Return to the HOME Menu?"),uiText("Active background operations will be cancelled safely.")}))running=false;
          beginScreenFx();break;
      }
    }
    const GLay layout=gridLayout();const int count=(int)g_visibleGames.size();
    sel=count?std::clamp(sel,0,count-1):0;top=count?(sel/(layout.cols*layout.rows))*layout.rows:0;
    pollUpdateNotification();renderGrid(sel,top);waitForNextFrame(!g_libraryScan.finalized);
  }

  // persist the launcher's global store (the emulator never touches launcher.ini).
  g_active=&g_global;
  if(launch) commitAll();
  storeSave(g_global, LAUNCHER_INI);

  const bool installLauncherUpdate=LauncherUpdate_ConsumeInstallationRequest();
  const LauncherUpdateSnapshot updateToInstall=LauncherUpdate_GetSnapshot();
  if(installLauncherUpdate){launch=false;g_pendingInstall=false;}

  // Prepare the chainload while SDL is still up. The bundled core is extracted
  // only on demand, keeping first boot and ordinary launcher-only use instant.
  bool willChain = false, willInstall = false;
  if((launch || g_pendingInstall) && envHasNextLoad()){
    const bool haveEmu=ensureEmu();
    bool configOk=true;
    if(launch){
      appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad);
      configOk=writeConfigYml(buildEffectiveSettings(launchKey));   // global + per-game -> config.yml
      appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
    }
    if(haveEmu&&configOk){ willInstall = g_pendingInstall; willChain = launch && !g_pendingInstall; }
    else if(!haveEmu){ modalMessageStatic("Emulator setup failed",{
      "Could not prepare the bundled Vita3K core.",
      "The SD card may be full or write-protected.",
      "","Free up space and try again."}); }
    else { modalMessageStatic("Launch configuration failed",{
      "Vita3K configuration could not be updated safely.",
      "The previous settings were preserved.",
      "Check free SD space and file permissions."
    }); }
  }

  cleanupLauncher();

  if(installLauncherUpdate){
    const bool installed=LauncherUpdate_InstallDownloaded(g_launcherNroPath);
    if(installed){
      if(!updateToInstall.release.tag.empty()){
        storeSet(g_global,INSTALLED_RELEASE_TAG_KEY,updateToInstall.release.tag.c_str());
        storeSave(g_global,LAUNCHER_INI);
      }
        return 0;
    }
    LauncherUpdateSnapshot failure=LauncherUpdate_GetSnapshot();
    return 0;
  }

  // envSetNextLoad(path, argv): the emulator parses "-r <TITLEID>" / "--install" from argv.
  // Pass "--return <this launcher>" so the emulator boots us back after installing.
  if(willInstall){ std::string a=std::string(EMU_NRO)+" --install"; if(!g_forwarderSelfPath.empty()) a+=" --return "+g_forwarderSelfPath; envSetNextLoad(EMU_NRO, a.c_str()); }
  else if(willChain){
    std::string args=std::string(EMU_NRO)+" -r "+launchTid;
#ifdef __SWITCH2__
    if(!strcmp(storeGet(g_global,CPU_BOOST_KEY,"false"),"true")) args+=" --cpu-boost";
    if(g_gameShareRequested){
      args+=" --gameshare";
      if(!strcmp(storeGet(g_global,GAMESHARE_PLAYER_KEY,"shared"),"guest")) args+=" --gameshare-guest-only";
    }
#endif
    if(!g_forwarderSelfPath.empty()) args+=" --return "+g_forwarderSelfPath;
    envSetNextLoad(EMU_NRO,args.c_str());
  }
  return 0;
}
