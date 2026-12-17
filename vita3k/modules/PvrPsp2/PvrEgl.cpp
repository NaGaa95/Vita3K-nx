// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

// EGL for PVR_PSP2 ports (libIMGEGL: each function as egl* and IMGegl*), on
// the host's EGL (PvrPsp2.h). The game's handles are small numbers kept here.
// A window surface is a host pbuffer of the window's size; each
// eglSwapBuffers reads it back into one of two Vita framebuffers and shows
// that one (sceDisplaySetFrameBuf), then waits for the swap interval's
// vblanks. Names and NIDs: PVR_PSP2 (GrapheneCt); its window and app hint
// structures are from its eglplatform.h and psp2_pvr_hint.h.

#include "PvrPsp2.h"

#include "../SceDisplay/SceDisplay.h"

#include <config/state.h>
#include <emuenv/state.h>
#include <kernel/state.h>
#include <mem/functions.h>
#include <renderer/types.h>
#include <modules/module_parent.h>
#include <util/align.h>
#include <util/log.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(VITA3K_SWITCH32)
#include <EGL/egl.h>
#define PVR_HOST_GLES 1
#endif

DECL_EXPORT(SceInt32, sceDisplayWaitSetFrameBufMulti, SceUInt vcount);

namespace {

constexpr uint32_t PVR_DISPLAY = 1; // the one display (EGL_DEFAULT_DISPLAY's)

// EGL's numbers (the same on every platform).
constexpr int32_t P_EGL_SUCCESS = 0x3000, P_EGL_NOT_INITIALIZED = 0x3001, P_EGL_BAD_ALLOC = 0x3003,
                  P_EGL_BAD_CONFIG = 0x3005, P_EGL_BAD_CONTEXT = 0x3006, P_EGL_BAD_DISPLAY = 0x3008,
                  P_EGL_BAD_MATCH = 0x3009, P_EGL_BAD_NATIVE_PIXMAP = 0x300A, P_EGL_BAD_PARAMETER = 0x300C,
                  P_EGL_BAD_SURFACE = 0x300D;
constexpr int32_t P_EGL_NONE = 0x3038, P_EGL_SURFACE_TYPE = 0x3033, P_EGL_RENDERABLE_TYPE = 0x3040,
                  P_EGL_DEPTH_SIZE = 0x3025, P_EGL_STENCIL_SIZE = 0x3026, P_EGL_WIDTH = 0x3057,
                  P_EGL_HEIGHT = 0x3056, P_EGL_CONTEXT_CLIENT_VERSION = 0x3098, P_EGL_PBUFFER_BIT = 0x0001,
                  P_EGL_WINDOW_BIT = 0x0004, P_EGL_OPENGL_ES_BIT = 0x0001, P_EGL_DRAW = 0x3059,
                  P_EGL_VENDOR = 0x3053, P_EGL_VERSION = 0x3054, P_EGL_EXTENSIONS = 0x3055,
                  P_EGL_CLIENT_APIS = 0x308D;
constexpr uint32_t P_EGL_OPENGL_ES_API = 0x30A0;

// Psp2NativeWindow (PVR_PSP2's eglplatform.h): its first fields.
struct Psp2NativeWindow {
    uint32_t type;
    uint32_t window_size;
    uint32_t num_flip_buffers;
    uint32_t flip_chain_thread_affinity;
};
constexpr int WINDOW_SIZES[][2] = { { 960, 544 }, { 480, 272 }, { 640, 368 }, { 720, 408 }, { 1280, 725 }, { 1920, 1088 } };

// GL's numbers for the frame's read-back.
constexpr uint32_t P_GL_FRAMEBUFFER = 0x8D40, P_GL_FRAMEBUFFER_BINDING = 0x8CA6, P_GL_PACK_ALIGNMENT = 0x0D05,
                   P_GL_RGBA = 0x1908, P_GL_UNSIGNED_BYTE = 0x1401, P_GL_VENDOR = 0x1F00, P_GL_RENDERER = 0x1F01,
                   P_GL_VERSION = 0x1F02;

#ifdef PVR_HOST_GLES
struct Surface {
    EGLSurface host = EGL_NO_SURFACE;
    int width = 0, height = 0, pitch = 0;
    bool window = false;
    Address frames[2] = {};
    int next = 0;
    int interval = 1;
    std::vector<uint8_t> staging;
    uint64_t shown = 0;
    // Over the last STATS frames: the game's own time (from one swap's end to the
    // next one's start), the read-back, the vblank wait, and swap to swap.
    double work_ms = 0, read_ms = 0, wait_ms = 0, frame_ms = 0;
    std::chrono::steady_clock::time_point last_swap{};
};
constexpr uint64_t STATS = 120;

struct State {
    std::mutex mutex;
    EGLDisplay display = EGL_NO_DISPLAY;
    bool ready = false;
    std::vector<EGLConfig> configs; // a game's config = its index + 1
    std::map<uint32_t, std::shared_ptr<Surface>> surfaces;
    std::map<uint32_t, EGLContext> contexts;
    std::map<uint32_t, int> context_versions;
    uint32_t next_surface = 0x5000, next_context = 0x6000;
    std::unordered_map<std::string, Address> procs;
};

State &state() {
    static State s;
    return s;
}

thread_local int32_t t_error = P_EGL_SUCCESS;
thread_local uint32_t t_draw = 0, t_read = 0, t_context = 0;
thread_local uint32_t t_api = P_EGL_OPENGL_ES_API;

uint32_t fail(int32_t error) {
    t_error = error;
    return 0;
}

uint32_t guest_config(State &s, EGLConfig config) {
    const auto it = std::find(s.configs.begin(), s.configs.end(), config);
    if (it != s.configs.end())
        return static_cast<uint32_t>(it - s.configs.begin()) + 1;
    s.configs.push_back(config);
    return static_cast<uint32_t>(s.configs.size());
}

EGLConfig host_config(State &s, uint32_t config) {
    return config >= 1 && config <= s.configs.size() ? s.configs[config - 1] : nullptr;
}

template <typename Fn>
Fn gl(const char *name) {
    return reinterpret_cast<Fn>(pvr_gl_proc(name));
}
#endif

struct Proc {
    const char *name;
    uint32_t nid;
};
const Proc PROCS[] = {
#define PVR_PROC(name, nid) { #name, nid },
#include "PvrProcs.inc"
#undef PVR_PROC
};

} // namespace

void *pvr_gl_proc(const char *name) {
#ifdef PVR_HOST_GLES
    return reinterpret_cast<void *>(eglGetProcAddress(name));
#else
    (void)name;
    return nullptr;
#endif
}

void pvr_gl_missing(const char *name) {
    static std::mutex mutex;
    static std::set<std::string> logged;
    const std::lock_guard<std::mutex> lock(mutex);
    if (logged.insert(name).second)
        LOG_ERROR("PowerVR port: {} is not available on this build", name);
}

bool pvr_psp2_is_driver_module(const std::string &module_path) {
#ifdef PVR_HOST_GLES
    static const char *const NAMES[] = { "libgpu_es4_ext", "libIMGEGL", "libGLESv1_CM", "libGLESv2", "libpvrPSP2_WSEGL", "libpvr2d" };
    const size_t slash = module_path.find_last_of("/:");
    std::string file = slash == std::string::npos ? module_path : module_path.substr(slash + 1);
    const size_t dot = file.find_last_of('.');
    if (dot != std::string::npos)
        file.resize(dot);
    for (const char *name : NAMES)
        if (std::equal(file.begin(), file.end(), name, name + std::strlen(name),
                [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); }))
            return true;
#else
    (void)module_path;
#endif
    return false;
}

bool pvr_psp2_app_uses_driver(const std::string &app_dir) {
#ifdef PVR_HOST_GLES
    for (const char *folder : { "/", "/sce_module/", "/module/" })
        for (const char *module : { "libgpu_es4_ext.suprx", "libIMGEGL.suprx", "libGLESv1_CM.suprx", "libGLESv2.suprx", "libpvrPSP2_WSEGL.suprx" })
            if (FILE *f = std::fopen((app_dir + folder + module).c_str(), "rb")) {
                std::fclose(f);
                return true;
            }
#else
    (void)app_dir;
#endif
    return false;
}

bool pvr_psp2_prepare_launch(EmuEnvState &emuenv, const std::string &app_path) {
    if (!pvr_psp2_app_uses_driver((emuenv.vita_fs_path / "ux0" / "app" / app_path).string())
        && !pvr_psp2_app_uses_driver((emuenv.vita_fs_path / "ux0" / "patch" / app_path).string()))
        return false;
#ifdef VITA3K_SWITCH32_VULKAN
    // Vista's own renderer on Vulkan (NVK): the game's OpenGL ES context is then
    // the only one on Mesa's nouveau driver. With Vista's OpenGL renderer beside
    // it (r50-r52), the two contexts on two threads broke nouveau's buffer lists
    // within seconds (Minecraft PE: "corrupt or oversized bufctx list", its
    // thread spinning in nvc0_bufctx_fence with the screen's lock held, Vista's
    // render thread waiting on that lock: the picture froze).
    LOG_INFO("{} brings the PowerVR driver: its EGL and OpenGL ES go to Mesa's, Vista's renderer is Vulkan", app_path);
    emuenv.backend_renderer = renderer::Backend::Vulkan;
    emuenv.cfg.current_config.backend_renderer = "Vulkan";
#else
    LOG_INFO("{} brings the PowerVR driver: its EGL and OpenGL ES go to Mesa's", app_path);
#endif
    emuenv.kernel.host_thread_stack_size = 1024 * 1024;
    return true;
}

// ---------------------------------------------------------------------------
// The functions (the same for egl* and IMGegl*).

#ifdef PVR_HOST_GLES

static uint32_t pvr_GetDisplay(uint32_t native) {
    (void)native; // EGL_DEFAULT_DISPLAY, the only one there is
    return PVR_DISPLAY;
}

static uint32_t pvr_Initialize(uint32_t dpy, int32_t *major, int32_t *minor) {
    if (dpy != PVR_DISPLAY)
        return fail(P_EGL_BAD_DISPLAY);
    State &s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.ready) {
        s.display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        EGLint host_major = 0, host_minor = 0;
        if (s.display == EGL_NO_DISPLAY || !eglInitialize(s.display, &host_major, &host_minor)) {
            const EGLint error = eglGetError();
            LOG_ERROR("PowerVR port: the host's EGL did not start (error {:#x})", error);
            return fail(error);
        }
        s.ready = true;
        const char *client_apis = eglQueryString(s.display, EGL_CLIENT_APIS);
        LOG_INFO("PowerVR port: its EGL answered by the host's EGL {}.{} ({})", host_major, host_minor,
            client_apis ? client_apis : "");
    }
    if (major)
        *major = 1;
    if (minor)
        *minor = 4;
    return 1;
}

static uint32_t pvr_Terminate(uint32_t dpy) {
    if (dpy != PVR_DISPLAY)
        return fail(P_EGL_BAD_DISPLAY);
    // The host's display is Vista's too: only this thread lets go of its context.
    EGLDisplay display = EGL_NO_DISPLAY;
    {
        State &s = state();
        const std::lock_guard<std::mutex> lock(s.mutex);
        if (s.ready)
            display = s.display;
    }
    if (display != EGL_NO_DISPLAY)
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    t_draw = t_read = t_context = 0;
    return 1;
}

static uint32_t pvr_Configs(const int32_t *attribs, uint32_t *configs, int32_t size, int32_t *count, bool choose) {
    State &s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.ready)
        return fail(P_EGL_NOT_INITIALIZED);
    std::vector<EGLint> list;
    int32_t renderable = P_EGL_OPENGL_ES_BIT, depth = -1, stencil = -1;
    bool surface_type = false;
    if (choose && attribs) {
        for (const int32_t *a = attribs; a[0] != P_EGL_NONE; a += 2) {
            int32_t value = a[1];
            if (a[0] == P_EGL_SURFACE_TYPE) {
                // Windows are pbuffers here.
                value = (value & ~P_EGL_WINDOW_BIT) | P_EGL_PBUFFER_BIT;
                surface_type = true;
            } else if (a[0] == P_EGL_RENDERABLE_TYPE) {
                renderable = value;
            } else if (a[0] == P_EGL_DEPTH_SIZE) {
                depth = value;
            } else if (a[0] == P_EGL_STENCIL_SIZE) {
                stencil = value;
            }
            list.push_back(a[0]);
            list.push_back(value);
        }
    }
    if (!surface_type) {
        list.push_back(P_EGL_SURFACE_TYPE);
        list.push_back(P_EGL_PBUFFER_BIT);
    }
    list.push_back(P_EGL_NONE);

    EGLint found = 0;
    std::vector<EGLConfig> host(std::max<int32_t>(size, 0) + 1);
    const EGLint want = configs ? std::max<int32_t>(size, 0) : 0;
    bool ok = choose ? eglChooseConfig(s.display, list.data(), configs ? host.data() : nullptr, want, &found)
                     : eglGetConfigs(s.display, configs ? host.data() : nullptr, want, &found);
    if (choose && ok && found == 0) {
        // Nothing has every one of the game's wishes: what it draws with.
        std::vector<EGLint> basic = { P_EGL_SURFACE_TYPE, P_EGL_PBUFFER_BIT, P_EGL_RENDERABLE_TYPE, renderable };
        if (depth > 0)
            basic.insert(basic.end(), { P_EGL_DEPTH_SIZE, depth });
        if (stencil > 0)
            basic.insert(basic.end(), { P_EGL_STENCIL_SIZE, stencil });
        basic.push_back(P_EGL_NONE);
        ok = eglChooseConfig(s.display, basic.data(), configs ? host.data() : nullptr, want, &found);
        LOG_WARN("PowerVR port: no config has all the game's attributes; {} with its basic ones", found);
    }
    if (!ok)
        return fail(eglGetError());
    if (configs)
        for (EGLint i = 0; i < found && i < want; i++)
            configs[i] = guest_config(s, host[i]);
    if (count)
        *count = found;
    return 1;
}

static uint32_t pvr_ChooseConfig(uint32_t dpy, const int32_t *attribs, uint32_t *configs, int32_t size, int32_t *count) {
    if (dpy != PVR_DISPLAY)
        return fail(P_EGL_BAD_DISPLAY);
    return pvr_Configs(attribs, configs, size, count, true);
}

static uint32_t pvr_GetConfigs(uint32_t dpy, uint32_t *configs, int32_t size, int32_t *count) {
    if (dpy != PVR_DISPLAY)
        return fail(P_EGL_BAD_DISPLAY);
    return pvr_Configs(nullptr, configs, size, count, false);
}

static uint32_t pvr_GetConfigAttrib(uint32_t dpy, uint32_t config, int32_t attribute, int32_t *value) {
    State &s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    const EGLConfig host = host_config(s, config);
    if (dpy != PVR_DISPLAY || !s.ready)
        return fail(P_EGL_BAD_DISPLAY);
    if (!host)
        return fail(P_EGL_BAD_CONFIG);
    EGLint result = 0;
    if (!eglGetConfigAttrib(s.display, host, attribute, &result))
        return fail(eglGetError());
    if (attribute == P_EGL_SURFACE_TYPE)
        result |= P_EGL_WINDOW_BIT;
    if (value)
        *value = result;
    return 1;
}

static uint32_t make_surface(EmuEnvState &emuenv, uint32_t config, int width, int height, bool window, const int32_t *pbuffer_attribs) {
    State &s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    const EGLConfig host = host_config(s, config);
    if (!s.ready)
        return fail(P_EGL_NOT_INITIALIZED);
    if (!host)
        return fail(P_EGL_BAD_CONFIG);
    std::vector<EGLint> attribs;
    if (window) {
        attribs = { P_EGL_WIDTH, width, P_EGL_HEIGHT, height, P_EGL_NONE };
    } else {
        for (const int32_t *a = pbuffer_attribs; a && a[0] != P_EGL_NONE; a += 2) {
            attribs.push_back(a[0]);
            attribs.push_back(a[1]);
        }
        attribs.push_back(P_EGL_NONE);
    }
    auto surface = std::make_shared<Surface>();
    surface->host = eglCreatePbufferSurface(s.display, host, attribs.data());
    if (surface->host == EGL_NO_SURFACE) {
        const EGLint error = eglGetError();
        LOG_ERROR("PowerVR port: no {} surface {}x{} (error {:#x})", window ? "window" : "pbuffer", width, height, error);
        return fail(error);
    }
    EGLint w = width, h = height;
    eglQuerySurface(s.display, surface->host, EGL_WIDTH, &w);
    eglQuerySurface(s.display, surface->host, EGL_HEIGHT, &h);
    surface->width = w;
    surface->height = h;
    surface->window = window;
    if (window) {
        if (w <= 0 || h <= 0) {
            eglDestroySurface(s.display, surface->host);
            return fail(P_EGL_BAD_PARAMETER);
        }
        // sceDisplaySetFrameBuf requires a 64-pixel aligned pitch (e.g. 480 -> 512, 720 -> 768).
        const int pitch = align(w, 64);
        surface->pitch = pitch;
        const uint32_t frame_bytes = static_cast<uint32_t>(static_cast<size_t>(pitch) * h * 4);
        const uint32_t staging_bytes = static_cast<uint32_t>(static_cast<size_t>(w) * h * 4);
        for (Address &frame : surface->frames) {
            frame = alloc_aligned(emuenv.mem, frame_bytes, "PowerVR port frame", 0x1000);
            if (!frame) {
                for (const Address allocated : surface->frames) {
                    if (allocated)
                        free(emuenv.mem, allocated);
                }
                eglDestroySurface(s.display, surface->host);
                LOG_ERROR("PowerVR port: no memory for its {}x{} frames", w, h);
                return fail(P_EGL_BAD_ALLOC);
            }
            std::memset(Ptr<uint8_t>(frame).get(emuenv.mem), 0, frame_bytes);
        }
        surface->staging.resize(staging_bytes);
        LOG_INFO("PowerVR port: window {}x{} (pitch {}), shown through two Vita framebuffers", w, h, pitch);
    }
    const uint32_t handle = s.next_surface++;
    s.surfaces.emplace(handle, std::move(surface));
    return handle;
}

static uint32_t pvr_CreateWindowSurface(EmuEnvState &emuenv, uint32_t dpy, uint32_t config, uint32_t window, const int32_t *attribs) {
    (void)attribs;
    if (dpy != PVR_DISPLAY)
        return fail(P_EGL_BAD_DISPLAY);
    int width = 960, height = 544;
    if (window && is_valid_addr_len(emuenv.mem, window, sizeof(Psp2NativeWindow))) {
        const Psp2NativeWindow *native = Ptr<Psp2NativeWindow>(window).get(emuenv.mem);
        if (native->window_size < std::size(WINDOW_SIZES)) {
            width = WINDOW_SIZES[native->window_size][0];
            height = WINDOW_SIZES[native->window_size][1];
        }
    }
    return make_surface(emuenv, config, width, height, true, nullptr);
}

static uint32_t pvr_CreatePbufferSurface(EmuEnvState &emuenv, uint32_t dpy, uint32_t config, const int32_t *attribs) {
    if (dpy != PVR_DISPLAY)
        return fail(P_EGL_BAD_DISPLAY);
    return make_surface(emuenv, config, 0, 0, false, attribs);
}

static uint32_t pvr_DestroySurface(uint32_t dpy, uint32_t surface) {
    State &s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    const auto it = s.surfaces.find(surface);
    if (dpy != PVR_DISPLAY)
        return fail(P_EGL_BAD_DISPLAY);
    if (it == s.surfaces.end())
        return fail(P_EGL_BAD_SURFACE);
    eglDestroySurface(s.display, it->second->host);
    // Its frames stay: the display may still be showing one.
    s.surfaces.erase(it);
    return 1;
}

static uint32_t pvr_QuerySurface(uint32_t dpy, uint32_t surface, int32_t attribute, int32_t *value) {
    State &s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    const auto it = s.surfaces.find(surface);
    if (dpy != PVR_DISPLAY)
        return fail(P_EGL_BAD_DISPLAY);
    if (it == s.surfaces.end())
        return fail(P_EGL_BAD_SURFACE);
    EGLint result = 0;
    if (!eglQuerySurface(s.display, it->second->host, attribute, &result))
        return fail(eglGetError());
    if (value)
        *value = result;
    return 1;
}

static uint32_t pvr_SurfaceAttrib(uint32_t dpy, uint32_t surface, int32_t attribute, int32_t value) {
    State &s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    const auto it = s.surfaces.find(surface);
    if (dpy != PVR_DISPLAY)
        return fail(P_EGL_BAD_DISPLAY);
    if (it == s.surfaces.end())
        return fail(P_EGL_BAD_SURFACE);
    return eglSurfaceAttrib(s.display, it->second->host, attribute, value) ? 1 : fail(eglGetError());
}

static uint32_t pvr_TexImage(uint32_t dpy, uint32_t surface, int32_t buffer, bool bind) {
    State &s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    const auto it = s.surfaces.find(surface);
    if (dpy != PVR_DISPLAY)
        return fail(P_EGL_BAD_DISPLAY);
    if (it == s.surfaces.end())
        return fail(P_EGL_BAD_SURFACE);
    const EGLBoolean ok = bind ? eglBindTexImage(s.display, it->second->host, buffer) : eglReleaseTexImage(s.display, it->second->host, buffer);
    return ok ? 1 : fail(eglGetError());
}

static uint32_t pvr_BindAPI(uint32_t api) {
    if (api != P_EGL_OPENGL_ES_API)
        return fail(P_EGL_BAD_PARAMETER); // the driver has OpenGL ES only
    t_api = api;
    return eglBindAPI(api) ? 1 : fail(eglGetError());
}

static uint32_t pvr_CreateContext(uint32_t dpy, uint32_t config, uint32_t share, const int32_t *attribs) {
    State &s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    const EGLConfig host = host_config(s, config);
    if (dpy != PVR_DISPLAY || !s.ready)
        return fail(P_EGL_BAD_DISPLAY);
    if (!host)
        return fail(P_EGL_BAD_CONFIG);
    int version = 1;
    for (const int32_t *a = attribs; a && a[0] != P_EGL_NONE; a += 2)
        if (a[0] == P_EGL_CONTEXT_CLIENT_VERSION)
            version = a[1];
    EGLContext share_host = EGL_NO_CONTEXT;
    if (share) {
        const auto it = s.contexts.find(share);
        if (it == s.contexts.end())
            return fail(P_EGL_BAD_CONTEXT);
        share_host = it->second;
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint host_attribs[] = { P_EGL_CONTEXT_CLIENT_VERSION, version, P_EGL_NONE };
    const EGLContext context = eglCreateContext(s.display, host, share_host, host_attribs);
    if (context == EGL_NO_CONTEXT) {
        const EGLint error = eglGetError();
        LOG_ERROR("PowerVR port: no OpenGL ES {} context (error {:#x})", version, error);
        return fail(error);
    }
    const uint32_t handle = s.next_context++;
    s.contexts.emplace(handle, context);
    s.context_versions.emplace(handle, version);
    LOG_INFO("PowerVR port: OpenGL ES {} context made", version);
    return handle;
}

static uint32_t pvr_DestroyContext(uint32_t dpy, uint32_t context) {
    State &s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    const auto it = s.contexts.find(context);
    if (dpy != PVR_DISPLAY)
        return fail(P_EGL_BAD_DISPLAY);
    if (it == s.contexts.end())
        return fail(P_EGL_BAD_CONTEXT);
    eglDestroyContext(s.display, it->second);
    s.contexts.erase(it);
    s.context_versions.erase(context);
    return 1;
}

static uint32_t pvr_MakeCurrent(uint32_t dpy, uint32_t draw, uint32_t read, uint32_t context) {
    State &s = state();
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLSurface host_draw = EGL_NO_SURFACE, host_read = EGL_NO_SURFACE;
    EGLContext host_context = EGL_NO_CONTEXT;
    {
        const std::lock_guard<std::mutex> lock(s.mutex);
        if (dpy != PVR_DISPLAY || !s.ready)
            return fail(P_EGL_BAD_DISPLAY);
        display = s.display;
        if (draw) {
            const auto it = s.surfaces.find(draw);
            if (it == s.surfaces.end())
                return fail(P_EGL_BAD_SURFACE);
            host_draw = it->second->host;
        }
        if (read) {
            const auto it = s.surfaces.find(read);
            if (it == s.surfaces.end())
                return fail(P_EGL_BAD_SURFACE);
            host_read = it->second->host;
        }
        if (context) {
            const auto it = s.contexts.find(context);
            if (it == s.contexts.end())
                return fail(P_EGL_BAD_CONTEXT);
            host_context = it->second;
        }
    }
    if (!eglMakeCurrent(display, host_draw, host_read, host_context)) {
        const EGLint error = eglGetError();
        LOG_ERROR("PowerVR port: its context could not be made current (error {:#x})", error);
        return fail(error);
    }
    const bool first = context && context != t_context;
    t_draw = draw;
    t_read = read;
    t_context = context;
    if (first) {
        using GetString = const unsigned char *(*)(uint32_t);
        static const GetString get_string = gl<GetString>("glGetString");
        if (get_string) {
            const char *version = reinterpret_cast<const char *>(get_string(P_GL_VERSION));
            const char *renderer = reinterpret_cast<const char *>(get_string(P_GL_RENDERER));
            const char *vendor = reinterpret_cast<const char *>(get_string(P_GL_VENDOR));
            LOG_INFO("PowerVR port: drawing with {} ({}, {})",
                version ? version : "?", renderer ? renderer : "?", vendor ? vendor : "?");
        }
    }
    return 1;
}

static uint32_t pvr_SwapBuffers(EmuEnvState &emuenv, SceUID thread_id, uint32_t dpy, uint32_t surface_handle) {
    State &s = state();
    std::shared_ptr<Surface> surface;
    {
        const std::lock_guard<std::mutex> lock(s.mutex);
        const auto it = s.surfaces.find(surface_handle);
        if (dpy != PVR_DISPLAY)
            return fail(P_EGL_BAD_DISPLAY);
        if (it == s.surfaces.end())
            return fail(P_EGL_BAD_SURFACE);
        surface = it->second;
    }
    if (!surface->window)
        return 1;
    if (surface_handle != t_draw)
        return fail(P_EGL_BAD_SURFACE);

    using GetIntegerv = void (*)(uint32_t, int *);
    using PixelStorei = void (*)(uint32_t, int);
    using BindFramebuffer = void (*)(uint32_t, uint32_t);
    using ReadPixels = void (*)(int, int, int, int, uint32_t, uint32_t, void *);
    static const auto get_integerv = gl<GetIntegerv>("glGetIntegerv");
    static const auto pixel_storei = gl<PixelStorei>("glPixelStorei");
    static const auto bind_framebuffer = gl<BindFramebuffer>("glBindFramebuffer");
    static const auto read_pixels = gl<ReadPixels>("glReadPixels");
    if (!get_integerv || !pixel_storei || !bind_framebuffer || !read_pixels) {
        pvr_gl_missing("glReadPixels");
        return fail(P_EGL_BAD_SURFACE);
    }

    const auto start = std::chrono::steady_clock::now();
    if (surface->last_swap != std::chrono::steady_clock::time_point{})
        surface->work_ms += std::chrono::duration<double, std::milli>(start - surface->last_swap).count();
    // The window's own picture, whatever the game has bound and set.
    int framebuffer = 0, pack = 4;
    get_integerv(P_GL_FRAMEBUFFER_BINDING, &framebuffer);
    get_integerv(P_GL_PACK_ALIGNMENT, &pack);
    if (framebuffer)
        bind_framebuffer(P_GL_FRAMEBUFFER, 0);
    pixel_storei(P_GL_PACK_ALIGNMENT, 4);
    const int w = surface->width, h = surface->height;
    read_pixels(0, 0, w, h, P_GL_RGBA, P_GL_UNSIGNED_BYTE, surface->staging.data());
    pixel_storei(P_GL_PACK_ALIGNMENT, pack);
    if (framebuffer)
        bind_framebuffer(P_GL_FRAMEBUFFER, static_cast<uint32_t>(framebuffer));

    // GL's rows go up from the bottom; the Vita's go down.
    const Address frame = surface->frames[surface->next];
    surface->next ^= 1;
    uint8_t *dst = Ptr<uint8_t>(frame).get(emuenv.mem);
    const size_t src_row = static_cast<size_t>(w) * 4;
    const size_t dst_row = static_cast<size_t>(surface->pitch) * 4;
    for (int y = 0; y < h; y++)
        std::memcpy(dst + static_cast<size_t>(y) * dst_row, surface->staging.data() + static_cast<size_t>(h - 1 - y) * src_row, src_row);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();

    SceDisplayFrameBuf fb{};
    fb.size = sizeof(fb);
    fb.base = Ptr<const void>(frame);
    fb.pitch = static_cast<SceUInt32>(surface->pitch);
    fb.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    fb.width = static_cast<SceUInt32>(w);
    fb.height = static_cast<SceUInt32>(h);
    CALL_EXPORT(_sceDisplaySetFrameBuf, &fb, SCE_DISPLAY_SETBUF_NEXTFRAME, nullptr);

    surface->shown++;
    surface->read_ms += ms;
    if (surface->shown == 1)
        LOG_INFO("PowerVR port: first frame shown ({}x{}, read back in {:.2f} ms)", w, h, ms);
    const auto waited = std::chrono::steady_clock::now();
    if (surface->interval > 0)
        CALL_EXPORT(sceDisplayWaitSetFrameBufMulti, static_cast<SceUInt>(surface->interval));
    const auto now = std::chrono::steady_clock::now();
    surface->wait_ms += std::chrono::duration<double, std::milli>(now - waited).count();
    if (surface->last_swap != std::chrono::steady_clock::time_point{})
        surface->frame_ms += std::chrono::duration<double, std::milli>(now - surface->last_swap).count();
    surface->last_swap = now;
    if (surface->shown % STATS == 0) {
        const double frame = surface->frame_ms / (STATS - 1);
        LOG_INFO("PowerVR port: {} frames, {:.1f} fps ({:.1f} ms a frame): the game's own {:.1f} ms, read back {:.2f} ms, vblank wait {:.2f} ms",
            surface->shown, frame > 0 ? 1000.0 / frame : 0.0, frame, surface->work_ms / STATS, surface->read_ms / STATS, surface->wait_ms / STATS);
        surface->work_ms = surface->read_ms = surface->wait_ms = surface->frame_ms = 0;
    }
    return 1;
}

static uint32_t pvr_SwapInterval(uint32_t dpy, int32_t interval) {
    State &s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    const auto it = s.surfaces.find(t_draw);
    if (dpy != PVR_DISPLAY)
        return fail(P_EGL_BAD_DISPLAY);
    if (it == s.surfaces.end())
        return fail(P_EGL_BAD_SURFACE);
    it->second->interval = std::clamp<int32_t>(interval, 0, 4);
    return 1;
}

static uint32_t pvr_GetCurrentContext() {
    return t_context;
}

static uint32_t pvr_GetCurrentSurface(int32_t which) {
    return which == P_EGL_DRAW ? t_draw : t_read;
}

static uint32_t pvr_GetCurrentDisplay() {
    return t_context ? PVR_DISPLAY : 0;
}

static int32_t pvr_GetError() {
    if (t_error != P_EGL_SUCCESS) {
        const int32_t error = t_error;
        t_error = P_EGL_SUCCESS;
        return error;
    }
    State &s = state();
    bool ready = false;
    {
        const std::lock_guard<std::mutex> lock(s.mutex);
        ready = s.ready;
    }
    return ready ? eglGetError() : P_EGL_SUCCESS;
}

static Ptr<const void> host_string(const char *text) {
    return Ptr<const void>(static_cast<Address>(reinterpret_cast<uintptr_t>(text)));
}

static Ptr<const void> pvr_QueryString(uint32_t dpy, int32_t name) {
    if (dpy != PVR_DISPLAY) {
        fail(P_EGL_BAD_DISPLAY);
        return Ptr<const void>();
    }
    switch (name) {
    case P_EGL_VENDOR: return host_string("Imagination Technologies");
    case P_EGL_VERSION: return host_string("1.4 Vista (PowerVR port on Mesa)");
    case P_EGL_CLIENT_APIS: return host_string("OpenGL_ES");
    case P_EGL_EXTENSIONS: return host_string("");
    default:
        fail(P_EGL_BAD_PARAMETER);
        return Ptr<const void>();
    }
}

static uint32_t pvr_QueryContext(uint32_t dpy, uint32_t context, int32_t attribute, int32_t *value) {
    State &s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    const auto it = s.contexts.find(context);
    if (dpy != PVR_DISPLAY)
        return fail(P_EGL_BAD_DISPLAY);
    if (it == s.contexts.end())
        return fail(P_EGL_BAD_CONTEXT);
    EGLint result = 0;
    if (!eglQueryContext(s.display, it->second, attribute, &result))
        return fail(eglGetError());
    if (value)
        *value = result;
    return 1;
}

static uint32_t pvr_WaitClient() {
    using Finish = void (*)();
    static const auto finish = gl<Finish>("glFinish");
    if (finish && t_context)
        finish();
    return 1;
}

static uint32_t pvr_ReleaseThread() {
    EGLDisplay display = EGL_NO_DISPLAY;
    {
        State &s = state();
        const std::lock_guard<std::mutex> lock(s.mutex);
        if (s.ready)
            display = s.display;
    }
    if (display != EGL_NO_DISPLAY)
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    t_draw = t_read = t_context = 0;
    t_api = P_EGL_OPENGL_ES_API;
    t_error = P_EGL_SUCCESS;
    return 1;
}

static Ptr<void> pvr_GetProcAddress(EmuEnvState &emuenv, const char *name) {
    if (!name)
        return Ptr<void>();
    State &s = state();
    const std::lock_guard<std::mutex> lock(s.mutex);
    if (const auto it = s.procs.find(name); it != s.procs.end())
        return Ptr<void>(it->second);
    for (const Proc &proc : PROCS) {
        if (std::strcmp(proc.name, name) != 0)
            continue;
        const Address stub = create_hle_stub(emuenv.mem, proc.nid, proc.name);
        s.procs.emplace(name, stub);
        return Ptr<void>(stub);
    }
    LOG_WARN("PowerVR port: eglGetProcAddress(\"{}\"): not there", name);
    s.procs.emplace(name, 0);
    return Ptr<void>();
}

#else // no host OpenGL ES: every function fails

static uint32_t pvr_GetDisplay(uint32_t) { return 0; }
static uint32_t pvr_Initialize(uint32_t, int32_t *, int32_t *) { return 0; }
static uint32_t pvr_Terminate(uint32_t) { return 1; }
static uint32_t pvr_ChooseConfig(uint32_t, const int32_t *, uint32_t *, int32_t, int32_t *count) {
    if (count)
        *count = 0;
    return 0;
}
static uint32_t pvr_GetConfigs(uint32_t, uint32_t *, int32_t, int32_t *count) {
    if (count)
        *count = 0;
    return 0;
}
static uint32_t pvr_GetConfigAttrib(uint32_t, uint32_t, int32_t, int32_t *) { return 0; }
static uint32_t pvr_CreateWindowSurface(EmuEnvState &, uint32_t, uint32_t, uint32_t, const int32_t *) { return 0; }
static uint32_t pvr_CreatePbufferSurface(EmuEnvState &, uint32_t, uint32_t, const int32_t *) { return 0; }
static uint32_t pvr_DestroySurface(uint32_t, uint32_t) { return 0; }
static uint32_t pvr_QuerySurface(uint32_t, uint32_t, int32_t, int32_t *) { return 0; }
static uint32_t pvr_SurfaceAttrib(uint32_t, uint32_t, int32_t, int32_t) { return 0; }
static uint32_t pvr_TexImage(uint32_t, uint32_t, int32_t, bool) { return 0; }
static uint32_t pvr_BindAPI(uint32_t) { return 0; }
static uint32_t pvr_CreateContext(uint32_t, uint32_t, uint32_t, const int32_t *) { return 0; }
static uint32_t pvr_DestroyContext(uint32_t, uint32_t) { return 0; }
static uint32_t pvr_MakeCurrent(uint32_t, uint32_t, uint32_t, uint32_t) { return 0; }
static uint32_t pvr_SwapBuffers(EmuEnvState &, SceUID, uint32_t, uint32_t) { return 0; }
static uint32_t pvr_SwapInterval(uint32_t, int32_t) { return 0; }
static uint32_t pvr_GetCurrentContext() { return 0; }
static uint32_t pvr_GetCurrentSurface(int32_t) { return 0; }
static uint32_t pvr_GetCurrentDisplay() { return 0; }
static int32_t pvr_GetError() { return 0x3001; }
static Ptr<const void> pvr_QueryString(uint32_t, int32_t) { return Ptr<const void>(); }
static uint32_t pvr_QueryContext(uint32_t, uint32_t, int32_t, int32_t *) { return 0; }
static uint32_t pvr_WaitClient() { return 1; }
static uint32_t pvr_ReleaseThread() { return 1; }
static Ptr<void> pvr_GetProcAddress(EmuEnvState &, const char *) { return Ptr<void>(); }

#endif

static uint32_t pvr_unsupported(const char *name) {
    LOG_WARN_ONCE("PowerVR port: {} is not supported", name);
#ifdef PVR_HOST_GLES
    t_error = P_EGL_BAD_MATCH;
#endif
    return 0;
}

// ---------------------------------------------------------------------------
// The exports, each under both of the library's names.

EXPORT(uint32_t, eglGetDisplay, uint32_t native) { return pvr_GetDisplay(native); }
EXPORT(uint32_t, IMGeglGetDisplay, uint32_t native) { return pvr_GetDisplay(native); }
EXPORT(uint32_t, eglInitialize, uint32_t dpy, int32_t *major, int32_t *minor) { return pvr_Initialize(dpy, major, minor); }
EXPORT(uint32_t, IMGeglInitialize, uint32_t dpy, int32_t *major, int32_t *minor) { return pvr_Initialize(dpy, major, minor); }
EXPORT(uint32_t, eglTerminate, uint32_t dpy) { return pvr_Terminate(dpy); }
EXPORT(uint32_t, IMGeglTerminate, uint32_t dpy) { return pvr_Terminate(dpy); }
EXPORT(uint32_t, eglChooseConfig, uint32_t dpy, const int32_t *attribs, uint32_t *configs, int32_t size, int32_t *count) { return pvr_ChooseConfig(dpy, attribs, configs, size, count); }
EXPORT(uint32_t, IMGeglChooseConfig, uint32_t dpy, const int32_t *attribs, uint32_t *configs, int32_t size, int32_t *count) { return pvr_ChooseConfig(dpy, attribs, configs, size, count); }
EXPORT(uint32_t, eglGetConfigs, uint32_t dpy, uint32_t *configs, int32_t size, int32_t *count) { return pvr_GetConfigs(dpy, configs, size, count); }
EXPORT(uint32_t, IMGeglGetConfigs, uint32_t dpy, uint32_t *configs, int32_t size, int32_t *count) { return pvr_GetConfigs(dpy, configs, size, count); }
EXPORT(uint32_t, eglGetConfigAttrib, uint32_t dpy, uint32_t config, int32_t attribute, int32_t *value) { return pvr_GetConfigAttrib(dpy, config, attribute, value); }
EXPORT(uint32_t, IMGeglGetConfigAttrib, uint32_t dpy, uint32_t config, int32_t attribute, int32_t *value) { return pvr_GetConfigAttrib(dpy, config, attribute, value); }
EXPORT(uint32_t, eglCreateWindowSurface, uint32_t dpy, uint32_t config, uint32_t window, const int32_t *attribs) { return pvr_CreateWindowSurface(emuenv, dpy, config, window, attribs); }
EXPORT(uint32_t, IMGeglCreateWindowSurface, uint32_t dpy, uint32_t config, uint32_t window, const int32_t *attribs) { return pvr_CreateWindowSurface(emuenv, dpy, config, window, attribs); }
EXPORT(uint32_t, eglCreatePbufferSurface, uint32_t dpy, uint32_t config, const int32_t *attribs) { return pvr_CreatePbufferSurface(emuenv, dpy, config, attribs); }
EXPORT(uint32_t, IMGeglCreatePbufferSurface, uint32_t dpy, uint32_t config, const int32_t *attribs) { return pvr_CreatePbufferSurface(emuenv, dpy, config, attribs); }
EXPORT(uint32_t, eglCreatePixmapSurface) { return pvr_unsupported(export_name); }
EXPORT(uint32_t, IMGeglCreatePixmapSurface) { return pvr_unsupported(export_name); }
EXPORT(uint32_t, eglCreatePbufferFromClientBuffer) { return pvr_unsupported(export_name); }
EXPORT(uint32_t, IMGeglCreatePbufferFromClientBuffer) { return pvr_unsupported(export_name); }
EXPORT(uint32_t, eglCopyBuffers) { return pvr_unsupported(export_name); }
EXPORT(uint32_t, IMGeglCopyBuffers) { return pvr_unsupported(export_name); }
EXPORT(uint32_t, eglDestroySurface, uint32_t dpy, uint32_t surface) { return pvr_DestroySurface(dpy, surface); }
EXPORT(uint32_t, IMGeglDestroySurface, uint32_t dpy, uint32_t surface) { return pvr_DestroySurface(dpy, surface); }
EXPORT(uint32_t, eglQuerySurface, uint32_t dpy, uint32_t surface, int32_t attribute, int32_t *value) { return pvr_QuerySurface(dpy, surface, attribute, value); }
EXPORT(uint32_t, IMGeglQuerySurface, uint32_t dpy, uint32_t surface, int32_t attribute, int32_t *value) { return pvr_QuerySurface(dpy, surface, attribute, value); }
EXPORT(uint32_t, eglSurfaceAttrib, uint32_t dpy, uint32_t surface, int32_t attribute, int32_t value) { return pvr_SurfaceAttrib(dpy, surface, attribute, value); }
EXPORT(uint32_t, IMGeglSurfaceAttrib, uint32_t dpy, uint32_t surface, int32_t attribute, int32_t value) { return pvr_SurfaceAttrib(dpy, surface, attribute, value); }
EXPORT(uint32_t, eglBindTexImage, uint32_t dpy, uint32_t surface, int32_t buffer) { return pvr_TexImage(dpy, surface, buffer, true); }
EXPORT(uint32_t, IMGeglBindTexImage, uint32_t dpy, uint32_t surface, int32_t buffer) { return pvr_TexImage(dpy, surface, buffer, true); }
EXPORT(uint32_t, eglReleaseTexImage, uint32_t dpy, uint32_t surface, int32_t buffer) { return pvr_TexImage(dpy, surface, buffer, false); }
EXPORT(uint32_t, IMGeglReleaseTexImage, uint32_t dpy, uint32_t surface, int32_t buffer) { return pvr_TexImage(dpy, surface, buffer, false); }
EXPORT(uint32_t, eglBindAPI, uint32_t api) { return pvr_BindAPI(api); }
EXPORT(uint32_t, IMGeglBindAPI, uint32_t api) { return pvr_BindAPI(api); }
EXPORT(uint32_t, eglQueryAPI) { return P_EGL_OPENGL_ES_API; }
EXPORT(uint32_t, IMGeglQueryAPI) { return P_EGL_OPENGL_ES_API; }
EXPORT(uint32_t, eglCreateContext, uint32_t dpy, uint32_t config, uint32_t share, const int32_t *attribs) { return pvr_CreateContext(dpy, config, share, attribs); }
EXPORT(uint32_t, IMGeglCreateContext, uint32_t dpy, uint32_t config, uint32_t share, const int32_t *attribs) { return pvr_CreateContext(dpy, config, share, attribs); }
EXPORT(uint32_t, eglDestroyContext, uint32_t dpy, uint32_t context) { return pvr_DestroyContext(dpy, context); }
EXPORT(uint32_t, IMGeglDestroyContext, uint32_t dpy, uint32_t context) { return pvr_DestroyContext(dpy, context); }
EXPORT(uint32_t, eglMakeCurrent, uint32_t dpy, uint32_t draw, uint32_t read, uint32_t context) { return pvr_MakeCurrent(dpy, draw, read, context); }
EXPORT(uint32_t, IMGeglMakeCurrent, uint32_t dpy, uint32_t draw, uint32_t read, uint32_t context) { return pvr_MakeCurrent(dpy, draw, read, context); }
EXPORT(uint32_t, eglSwapBuffers, uint32_t dpy, uint32_t surface) { return pvr_SwapBuffers(emuenv, thread_id, dpy, surface); }
EXPORT(uint32_t, IMGeglSwapBuffers, uint32_t dpy, uint32_t surface) { return pvr_SwapBuffers(emuenv, thread_id, dpy, surface); }
EXPORT(uint32_t, eglSwapInterval, uint32_t dpy, int32_t interval) { return pvr_SwapInterval(dpy, interval); }
EXPORT(uint32_t, IMGeglSwapInterval, uint32_t dpy, int32_t interval) { return pvr_SwapInterval(dpy, interval); }
EXPORT(uint32_t, eglGetCurrentContext) { return pvr_GetCurrentContext(); }
EXPORT(uint32_t, IMGeglGetCurrentContext) { return pvr_GetCurrentContext(); }
EXPORT(uint32_t, eglGetCurrentSurface, int32_t which) { return pvr_GetCurrentSurface(which); }
EXPORT(uint32_t, IMGeglGetCurrentSurface, int32_t which) { return pvr_GetCurrentSurface(which); }
EXPORT(uint32_t, eglGetCurrentDisplay) { return pvr_GetCurrentDisplay(); }
EXPORT(uint32_t, IMGeglGetCurrentDisplay) { return pvr_GetCurrentDisplay(); }
EXPORT(int32_t, eglGetError) { return pvr_GetError(); }
EXPORT(int32_t, IMGeglGetError) { return pvr_GetError(); }
EXPORT(Ptr<const void>, eglQueryString, uint32_t dpy, int32_t name) { return pvr_QueryString(dpy, name); }
EXPORT(Ptr<const void>, IMGeglQueryString, uint32_t dpy, int32_t name) { return pvr_QueryString(dpy, name); }
EXPORT(uint32_t, eglQueryContext, uint32_t dpy, uint32_t context, int32_t attribute, int32_t *value) { return pvr_QueryContext(dpy, context, attribute, value); }
EXPORT(uint32_t, IMGeglQueryContext, uint32_t dpy, uint32_t context, int32_t attribute, int32_t *value) { return pvr_QueryContext(dpy, context, attribute, value); }
EXPORT(uint32_t, eglWaitClient) { return pvr_WaitClient(); }
EXPORT(uint32_t, IMGeglWaitClient) { return pvr_WaitClient(); }
EXPORT(uint32_t, eglWaitGL) { return pvr_WaitClient(); }
EXPORT(uint32_t, IMGeglWaitGL) { return pvr_WaitClient(); }
EXPORT(uint32_t, eglWaitNative, int32_t engine) { return 1; }
EXPORT(uint32_t, IMGeglWaitNative, int32_t engine) { return 1; }
EXPORT(uint32_t, eglReleaseThread) { return pvr_ReleaseThread(); }
EXPORT(uint32_t, IMGeglReleaseThread) { return pvr_ReleaseThread(); }
EXPORT(Ptr<void>, eglGetProcAddress, const char *name) { return pvr_GetProcAddress(emuenv, name); }
EXPORT(Ptr<void>, IMGeglGetProcAddress, const char *name) { return pvr_GetProcAddress(emuenv, name); }

// ---------------------------------------------------------------------------
// libgpu_es4_ext: the app hints a port sets before its first EGL call (which
// modules the driver loads, its heaps). Nothing to set here.

// PVRSRV_PSP2_APPHINT (psp2_pvr_hint.h): ten words, then the module paths.
constexpr uint32_t APPHINT_WINDOW_SYSTEM = 40, APPHINT_GLES1 = 296, APPHINT_GLES2 = 552;

EXPORT(uint32_t, PVRSRVInitializeAppHint, char *hint) {
    if (!hint)
        return 0;
    // The paths the game may leave as they are: empty, not its stack's old bytes.
    for (const uint32_t path : { APPHINT_WINDOW_SYSTEM, APPHINT_GLES1, APPHINT_GLES2 })
        hint[path] = 0;
    return 1;
}

EXPORT(uint32_t, PVRSRVCreateVirtualAppHint, const char *hint) {
    if (hint)
        LOG_INFO("PowerVR port: its app hint asks for GLES1 \"{:.255}\", GLES2 \"{:.255}\", window system \"{:.255}\"",
            hint + APPHINT_GLES1, hint + APPHINT_GLES2, hint + APPHINT_WINDOW_SYSTEM);
    return 1;
}
