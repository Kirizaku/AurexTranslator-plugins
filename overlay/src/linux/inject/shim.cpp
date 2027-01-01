/******************************************************************************
    at-overlay - in-game overlay for AurexTranslator

    Copyright (C) 2026 by Daniil Nabiulin
    Copyright (C) 2020 by flightlessmango (MangoHud, MIT)

    This program is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
******************************************************************************/

/*
Shim library

NOTE: Structure derived from MangoHud (MIT) — src/gl/shim.c for the
LD_PRELOAD-shim-plus-lazy-load design, the dlsym override that returns our
own trampolines and load_adjacent_main_lib(); src/blacklist.cpp
for the process-name detection and the built-in blacklist entries.
Modifications:
  - Hook implementations are resolved through a single exported getter
    (at_overlay_resolve_hook) with per-symbol atomic caching, instead of
    MangoHud's per-call real_dlsym() on the loaded library.
  - The hooked symbol set follows third_party/obs-vkcapture/glinject.c, not
    MangoHud's; glXCreateWindow comes from obs-vkcapture commit c7410bb.
    eglCreateWindowSurface is not intercepted by this shim
  - Added dlvsym override, eager constructor load (AT_OVERLAY_LAZY),
    and the /etc + ~/.config blacklist files.

Small (~30 KB) library suitable for LD_PRELOAD in every child process. It
exports thin trampolines for the GL/EGL swap entry points and lazy-loads
the heavy main library (libat-overlay-opengl.so, ~900 KB with ImGui) only
when something graphics-related actually starts happening.

Design notes:

  - This shim DOES export dlsym / dlvsym (see the bottom of this file and
    shim.version). It has to: some games dlopen libGL.so.1 and dlsym
    "glXSwapBuffers" out of it, bypassing the PLT and therefore bypassing
    our trampolines entirely.

    The obvious hazard is recursion. We are loaded with LD_PRELOAD, so we
    sit *first* in the symbol search order — every dlsym call anywhere in
    the process lands in our hook, and if the hook itself called dlsym to
    find the real dlsym, it would re-enter forever. RTLD_NEXT lookups don't
    save us either; they are fragile on glibc 2.34+ where libdl was folded
    into libc.

    The way out is elfhacks: real_dlsym() walks the ELF symbol tables of
    the loaded objects directly (libdl.so first, then libc.so), with zero
    PLT involvement, so it can find dlsym without calling dlsym. See
    resolve_real_dl_once() below.

    Note the deliberate asymmetry with the main library, which has its own
    elfhacks-based dlsym override in src/dlsym.c for the same purpose. The
    shim's copy exists so the hook is live from process start, before
    anything has pulled the main library in.

  - The main library uses RTLD_LOCAL without RTLD_DEEPBIND. Deep binding can
    mix C++ allocators when a game overrides operator new/delete and libstdc++
    was already loaded globally. GL entry points are resolved explicitly

  - A blacklist (built-in plus AT_OVERLAY_BLACKLIST=name1:name2 plus
    /etc/aurextranslator/blacklist.conf plus
    $XDG_CONFIG_HOME/AurexTranslator/blacklist.conf, same app folder the
    at-overlay launcher script itself resolves plugins from) skips the
    main-library load entirely for known non-game processes.
*/

#include <X11/Xlib.h>
#include "wayland_color.h"
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <link.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern "C" {
#include "elfhacks.h"
#include "utils.h"
}

extern "C" char* program_invocation_short_name;

#define EXPORT extern "C" __attribute__((visibility("default")))
#define LOG(...) do { \
    if (g_debug) \
        shim_log(__VA_ARGS__); \
} while (0)

static void shim_log(const char* format, ...)
{
    const int saved_errno = errno;
    static FILE* const file = hlog_file();
    FILE* const outputs[] = {stderr, file};
    va_list args;
    va_start(args, format);
    for (FILE* output : outputs) {
        if (!output)
            continue;
        va_list copy;
        va_copy(copy, args);
        flockfile(output);
        std::fprintf(output, "[at-overlay/shim:%d] ", (int)getpid());
        std::vfprintf(output, format, copy);
        std::fputc('\n', output);
        std::fflush(output);
        funlockfile(output);
        va_end(copy);
    }
    va_end(args);
    errno = saved_errno;
}

static void* real_dlsym(void* handle, const char* name);
static void* real_dlvsym(void* handle, const char* name, const char* version);

// ===============================================================
// Globals
// ===============================================================

static bool g_debug = false;

static std::atomic<int> g_kb_hook_off{0};   // AT_OVERLAY_NO_WL_KEYBOARD: the Wayland keyboard listeners are left alone
static std::atomic<int> g_x11_raw_off{0};   // AT_OVERLAY_NO_X11_RAW: the game's raw mouse input (X11) is left alone
using WlDisconnectCallback = void (*)(void*);
static pthread_mutex_t g_wl_disconnect_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_wl_dispatch_mutex = PTHREAD_MUTEX_INITIALIZER;
static WlDisconnectCallback g_wl_disconnect_callbacks[8]{};
static size_t g_wl_disconnect_callback_count = 0;
static std::atomic<bool> g_main_load_attempted{false};
static void* g_main_handle = nullptr;
typedef void* (*resolve_fn_t)(const char*);
static resolve_fn_t g_resolve = nullptr;
static bool g_skip_via_blacklist = false;

static void* g_glXGetProcAddress      = nullptr;
static void* g_glXGetProcAddressARB   = nullptr;
static void* g_glXSwapBuffers         = nullptr;
static void* g_glXSwapBuffersMscOML   = nullptr;
static void* g_glXDestroyContext      = nullptr;
static void* g_glXCreateWindow        = nullptr;
static void* g_eglGetProcAddress      = nullptr;
static void* g_eglSwapBuffers         = nullptr;
static void* g_eglDestroyContext      = nullptr;
static void* g_eglGetDisplay = nullptr;
static void* g_eglGetPlatformDisplay = nullptr;
static void* g_eglGetPlatformDisplayEXT = nullptr;
static void* g_eglCreateWindowSurface = nullptr;
static void* g_eglCreatePlatformWindowSurface = nullptr;
static void* g_eglCreatePlatformWindowSurfaceEXT = nullptr;

static pthread_mutex_t g_load_mutex = PTHREAD_MUTEX_INITIALIZER;

// ===============================================================
// Blacklist
// ===============================================================

// Modelled on MangoHud's src/blacklist.cpp.
//
// Process names go in `kBuiltinBlacklist` (exact match). Additional names can
// be added via the AT_OVERLAY_BLACKLIST=name1:name2 env var, or one-per-line
// in /etc/aurextranslator/blacklist.conf or
// $XDG_CONFIG_HOME/AurexTranslator/blacklist.conf (falls back to
// ~/.config/AurexTranslator/blacklist.conf, same as everywhere else in the app
// ===============================================================

static size_t read_cmdline(char* buf, size_t cap)
{
    int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, cap - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = '\0';
    return (size_t)n;
}

static const char* path_basename(const char* p)
{
    if (!p) return "";
    const char* slash = std::strrchr(p, '/');
    return slash ? slash + 1 : p;
}

static const char* get_native_exe_basename()
{
    static char exe_path[512] = {0};
    static const char* cached = nullptr;
    if (cached) return cached;
    ssize_t n = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (n <= 0) { cached = ""; return cached; }
    exe_path[n] = '\0';
    cached = path_basename(exe_path);
    return cached;
}

static const char* get_wine_exe_name()
{
    static char cmdline[4096];
    static char wine_exe[256] = {0};
    static bool inited = false;
    static const char* cached = nullptr;

    if (inited) return cached;
    inited = true;

    size_t n = read_cmdline(cmdline, sizeof(cmdline));
    if (n == 0) return nullptr;

    const char* argv0 = cmdline;
    const char* argv0_base = path_basename(argv0);
    bool is_wine =
        std::strcmp(argv0_base, "wine")           == 0 ||
        std::strcmp(argv0_base, "wine64")         == 0 ||
        std::strcmp(argv0_base, "wine-preloader") == 0 ||
        std::strcmp(argv0_base, "wine64-preloader") == 0;
    if (!is_wine) return nullptr;

    size_t argv0_len = std::strlen(argv0);
    if (argv0_len + 1 >= n) return nullptr;
    const char* argv1 = argv0 + argv0_len + 1;
    const char* argv1_base = path_basename(argv1);

    const char* bs = std::strrchr(argv1_base, '\\');
    if (bs) argv1_base = bs + 1;

    if (argv1_base[0] == '\0') return nullptr;

    std::strncpy(wine_exe, argv1_base, sizeof(wine_exe) - 1);
    cached = wine_exe;
    return cached;
}

static const char* get_proc_name()
{
    if (const char* w = get_wine_exe_name()) return w;
    return get_native_exe_basename();
}

// MangoHud blacklist (src/blacklist.cpp)
static const char* const kBuiltinBlacklist[] = {
    "Amazon Games UI.exe",
    "Battle.net.exe",
    "BethesdaNetLauncher.exe",
    "CypressLauncher.exe",
    "EADesktop.exe",
    "EALauncher.exe",
    "EpicGamesLauncher.exe",
    "EpicWebHelper.exe",
    "explorer.exe",
    "ffxivlauncher.exe",
    "ffxivlauncher64.exe",
    "GalaxyClient.exe",
    "gamescope",
    "GardenGate_Launcher.exe",
    "gldriverquery",
    "halloy",
    "IGOProxy.exe",
    "IGOProxy64.exe",
    "iexplore.exe",
    "InsurgencyEAC.exe",
    "KanvasLauncher.exe",
    "Launcher",                       // Paradox Interactive launcher
    "LeagueClient.exe",
    "LeagueClientUxRender.exe",
    "MarneLauncher.exe",
    "MarvelRivals_Launcher.exe",
    "monado-service",
    "Origin.exe",
    "OriginThinSetupInternal.exe",
    "plutonium.exe",
    "plutonium-launcher-win32.exe",
    "REDlauncher.exe",
    "REDprelauncher.exe",
    "RSI Launcher.exe",
    "rundll32.exe",
    "SocialClubHelper.exe",
    "StarCitizen_Launcher.exe",
    "steam",
    "Steam.exe",
    "steamwebhelper",
    "steamwebhelper.exe",
    "tabtip.exe",
    "UplayWebCore.exe",
    "vrcompositor",
    "vulkandriverquery",
    nullptr,
};

static bool exact_match_in(const char* name, const char* const* list)
{
    if (!name || !*name) return false;
    for (const char* const* p = list; *p; ++p) {
        if (std::strcmp(name, *p) == 0) return true;
    }
    return false;
}

static bool name_in_colon_list(const char* name, const char* list)
{
    if (!list || !*list || !name || !*name) return false;
    const size_t nl = std::strlen(name);
    const char* p = list;
    while (*p) {
        const char* sep = std::strchr(p, ':');
        size_t len = sep ? (size_t)(sep - p) : std::strlen(p);
        if (len == nl && std::memcmp(p, name, nl) == 0) return true;
        if (!sep) break;
        p = sep + 1;
    }
    return false;
}

static bool name_in_file(const char* name, const char* path)
{
    FILE* f = std::fopen(path, "r");
    if (!f) return false;
    char line[512];
    bool found = false;
    while (std::fgets(line, sizeof(line), f)) {
        char* p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || *p == '\0') continue;
        size_t n = std::strlen(p);
        while (n > 0 && (p[n - 1] == '\n' || p[n - 1] == ' ' || p[n - 1] == '\r'))
            p[--n] = '\0';
        if (n == 0) continue;
        if (std::strcmp(p, name) == 0) { found = true; break; }
    }
    std::fclose(f);
    return found;
}

static bool is_blacklisted()
{
    const char* name = get_proc_name();
    if (!name || !*name) return false;

    if (exact_match_in(name, kBuiltinBlacklist)) {
        LOG("blacklist (builtin): %s", name);
        return true;
    }
    const char* env = std::getenv("AT_OVERLAY_BLACKLIST");
    if (env && name_in_colon_list(name, env)) {
        LOG("blacklist (env): %s", name);
        return true;
    }
    if (name_in_file(name, "/etc/aurextranslator/blacklist.conf")) {
        LOG("blacklist (/etc): %s", name);
        return true;
    }

    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    const char* home = std::getenv("HOME");
    if ((xdg && *xdg) || home) {
        char path[1024];
        if (xdg && *xdg)
            std::snprintf(path, sizeof(path), "%s/AurexTranslator/blacklist.conf", xdg);
        else
            std::snprintf(path, sizeof(path), "%s/.config/AurexTranslator/blacklist.conf", home);
        if (name_in_file(name, path)) {
            LOG("blacklist (~/.config): %s", name);
            return true;
        }
    }
    return false;
}

// ===============================================================
// Lazy load of the main library
// ===============================================================

#if UINTPTR_MAX == 0xFFFFFFFFFFFFFFFFULL
static const char* kMainLibCandidates[] = {
    "libat-overlay-opengl_x64.so",
    nullptr,
};
#else
static const char* kMainLibCandidates[] = {
    "libat-overlay-opengl_x86.so",
    nullptr,
};
#endif

#ifdef __GLIBC__
static void* load_adjacent_main_lib(int flags)
{
    Dl_info info = {};
    void* extra_info = nullptr;

    // Any symbol in this shared object will do; g_debug is convenient
    if (!dladdr1(&g_debug, &info, &extra_info, RTLD_DL_LINKMAP)) {
        LOG("dladdr1 failed: %s", dlerror());
        return nullptr;
    }

    const struct link_map* map = (const struct link_map*)extra_info;
    if (!map || !map->l_name || !map->l_name[0]) {
        LOG("dladdr1: no link_map path for self");
        return nullptr;
    }

    char self[PATH_MAX];
    if (!realpath(map->l_name, self)) {
        LOG("realpath(%s) failed: %s", map->l_name, std::strerror(errno));
        return nullptr;
    }

    char* slash = std::strrchr(self, '/');
    if (!slash) return nullptr;
    *slash = '\0';

    for (const char** c = kMainLibCandidates; *c; ++c) {
        char lib[PATH_MAX];
        if (std::snprintf(lib, sizeof(lib), "%s/%s", self, *c) >= (int)sizeof(lib))
            continue;
        void* h = dlopen(lib, flags);
        if (h) {
            LOG("dlopen(%s) ok (adjacent)", lib);
            return h;
        }
        LOG("dlopen(%s) failed: %s", lib, dlerror());
    }
    return nullptr;
}
#endif

static bool load_main_locked()
{
    if (g_main_handle) return true;
    if (g_main_load_attempted.load()) return g_main_handle != nullptr;
    g_main_load_attempted.store(true);

    if (is_blacklisted()) {
        g_skip_via_blacklist = true;
        return false;
    }

    const char* override_path = std::getenv("AT_OVERLAY_OPENGL_LIB");
    const int   flags         = RTLD_LAZY | RTLD_LOCAL;

    if (override_path && *override_path) {
        g_main_handle = dlopen(override_path, flags);
        if (!g_main_handle)
            LOG("dlopen(%s) failed: %s", override_path, dlerror());
    }
#ifdef __GLIBC__
    if (!g_main_handle) {
        g_main_handle = load_adjacent_main_lib(flags);
    }
#endif
    if (!g_main_handle) {
        for (const char** c = kMainLibCandidates; *c; ++c) {
            g_main_handle = dlopen(*c, flags);
            if (g_main_handle) {
                LOG("dlopen(%s) ok", *c);
                break;
            }
        }
    }
    if (!g_main_handle) {
        LOG("could not load main library: %s", dlerror());
        return false;
    }

    g_resolve = (resolve_fn_t)real_dlsym(g_main_handle, "at_overlay_resolve_hook");
    if (!g_resolve) {
        LOG("main library missing at_overlay_resolve_hook — wrong version?");
        dlclose(g_main_handle);
        g_main_handle = nullptr;
        return false;
    }
    return true;
}

static bool ensure_main()
{
    if (g_main_handle) return true;
    if (g_skip_via_blacklist) return false;
    pthread_mutex_lock(&g_load_mutex);
    bool ok = load_main_locked();
    pthread_mutex_unlock(&g_load_mutex);
    return ok;
}

static void* resolve(const char* name, void** slot)
{
    void* p = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (p) return p;
    if (!ensure_main()) return nullptr;
    p = g_resolve(name);
    __atomic_store_n(slot, p, __ATOMIC_RELEASE);
    return p;
}

// ===============================================================
// Constructor
// ===============================================================

__attribute__((constructor))
static void shim_ctor()
{
    g_debug = (std::getenv("AT_OVERLAY_DEBUG_SHIM") != nullptr);
    g_kb_hook_off.store(std::getenv("AT_OVERLAY_NO_WL_KEYBOARD") != nullptr ? 1 : 0);
    g_x11_raw_off.store(std::getenv("AT_OVERLAY_NO_X11_RAW") != nullptr ? 1 : 0);
    LOG("loaded into %s", program_invocation_short_name ? program_invocation_short_name : "?");

    if (!std::getenv("AT_OVERLAY_LAZY")) {
        (void)ensure_main();
    }
}

EXPORT void* glXGetProcAddress(const char* procName)
{
    typedef void* (*F)(const char*);
    void* p = resolve("glXGetProcAddress", &g_glXGetProcAddress);
    if (p) return ((F)p)(procName);
    static F real = (F)real_dlsym(RTLD_NEXT, "glXGetProcAddress");
    return real ? real(procName) : nullptr;
}

EXPORT void* glXGetProcAddressARB(const char* procName)
{
    typedef void* (*F)(const char*);
    void* p = resolve("glXGetProcAddressARB", &g_glXGetProcAddressARB);
    if (p) return ((F)p)(procName);
    static F real = (F)real_dlsym(RTLD_NEXT, "glXGetProcAddressARB");
    return real ? real(procName) : nullptr;
}

EXPORT void glXSwapBuffers(void* display, void* drawable)
{
    typedef void (*F)(void*, void*);
    void* p = resolve("glXSwapBuffers", &g_glXSwapBuffers);
    if (p) {
        ((F)p)(display, drawable);
        return;
    }
    static F real = (F)real_dlsym(RTLD_NEXT, "glXSwapBuffers");
    if (real) real(display, drawable);
}

EXPORT int64_t glXSwapBuffersMscOML(void* display, void* drawable,
                                    int64_t target_msc, int64_t divisor,
                                    int64_t remainder)
{
    typedef int64_t (*F)(void*, void*, int64_t, int64_t, int64_t);
    void* p = resolve("glXSwapBuffersMscOML", &g_glXSwapBuffersMscOML);
    if (p) return ((F)p)(display, drawable, target_msc, divisor, remainder);
    static F real = (F)real_dlsym(RTLD_NEXT, "glXSwapBuffersMscOML");
    return real ? real(display, drawable, target_msc, divisor, remainder) : -1;
}

EXPORT void glXDestroyContext(void* display, void* context)
{
    typedef void (*F)(void*, void*);
    void* p = resolve("glXDestroyContext", &g_glXDestroyContext);
    if (p) {
        ((F)p)(display, context);
        return;
    }
    static F real = (F)real_dlsym(RTLD_NEXT, "glXDestroyContext");
    if (real) real(display, context);
}

EXPORT unsigned long glXCreateWindow(void* display, void* config,
                                     unsigned long win, const int* attribList)
{
    typedef unsigned long (*F)(void*, void*, unsigned long, const int*);
    void* p = resolve("glXCreateWindow", &g_glXCreateWindow);
    if (p) return ((F)p)(display, config, win, attribList);
    static F real = (F)real_dlsym(RTLD_NEXT, "glXCreateWindow");
    return real ? real(display, config, win, attribList) : 0;
}

EXPORT void* eglGetProcAddress(const char* procName)
{
    typedef void* (*F)(const char*);
    void* p = resolve("eglGetProcAddress", &g_eglGetProcAddress);
    if (p) return ((F)p)(procName);
    static F real = (F)real_dlsym(RTLD_NEXT, "eglGetProcAddress");
    return real ? real(procName) : nullptr;
}

EXPORT unsigned eglSwapBuffers(void* display, void* surface)
{
    typedef unsigned (*F)(void*, void*);
    void* p = resolve("eglSwapBuffers", &g_eglSwapBuffers);
    if (p) return ((F)p)(display, surface);
    static F real = (F)real_dlsym(RTLD_NEXT, "eglSwapBuffers");
    return real ? real(display, surface) : 0;
}

EXPORT void* eglGetDisplay(void* native)
{
    typedef void* (*F)(void*);
    void* p = resolve("eglGetDisplay", &g_eglGetDisplay);
    if (p) return ((F)p)(native);
    static F real = (F)real_dlsym(RTLD_NEXT, "eglGetDisplay");
    return real ? real(native) : nullptr;
}

EXPORT void* eglGetPlatformDisplay(unsigned platform, void* native, const void* attribs)
{
    typedef void* (*F)(unsigned, void*, const void*);
    void* p = resolve("eglGetPlatformDisplay", &g_eglGetPlatformDisplay);
    if (p) return ((F)p)(platform, native, attribs);
    static F real = (F)real_dlsym(RTLD_NEXT, "eglGetPlatformDisplay");
    return real ? real(platform, native, attribs) : nullptr;
}

EXPORT void* eglGetPlatformDisplayEXT(unsigned platform, void* native, const int* attribs)
{
    typedef void* (*F)(unsigned, void*, const int*);
    void* p = resolve("eglGetPlatformDisplayEXT", &g_eglGetPlatformDisplayEXT);
    if (p) return ((F)p)(platform, native, attribs);
    static F real = (F)real_dlsym(RTLD_NEXT, "eglGetPlatformDisplayEXT");
    return real ? real(platform, native, attribs) : nullptr;
}

EXPORT void* eglCreateWindowSurface(void* dpy, void* config, unsigned long win, const int* attribs)
{
    typedef void* (*F)(void*, void*, unsigned long, const int*);
    void* p = resolve("eglCreateWindowSurface", &g_eglCreateWindowSurface);
    if (p) return ((F)p)(dpy, config, win, attribs);
    static F real = (F)real_dlsym(RTLD_NEXT, "eglCreateWindowSurface");
    return real ? real(dpy, config, win, attribs) : nullptr;
}

EXPORT void* eglCreatePlatformWindowSurface(void* dpy, void* config, void* win, const void* attribs)
{
    typedef void* (*F)(void*, void*, void*, const void*);
    void* p = resolve("eglCreatePlatformWindowSurface", &g_eglCreatePlatformWindowSurface);
    if (p) return ((F)p)(dpy, config, win, attribs);
    static F real = (F)real_dlsym(RTLD_NEXT, "eglCreatePlatformWindowSurface");
    return real ? real(dpy, config, win, attribs) : nullptr;
}

EXPORT void* eglCreatePlatformWindowSurfaceEXT(void* dpy, void* config, void* win, const int* attribs)
{
    typedef void* (*F)(void*, void*, void*, const int*);
    void* p = resolve("eglCreatePlatformWindowSurfaceEXT", &g_eglCreatePlatformWindowSurfaceEXT);
    if (p) return ((F)p)(dpy, config, win, attribs);
    static F real = (F)real_dlsym(RTLD_NEXT, "eglCreatePlatformWindowSurfaceEXT");
    return real ? real(dpy, config, win, attribs) : nullptr;
}

EXPORT unsigned eglDestroyContext(void* display, void* context)
{
    typedef unsigned (*F)(void*, void*);
    void* p = resolve("eglDestroyContext", &g_eglDestroyContext);
    if (p) return ((F)p)(display, context);
    static F real = (F)real_dlsym(RTLD_NEXT, "eglDestroyContext");
    return real ? real(display, context) : 0;
}

// ===============================================================
// real_dlsym/real_dlvsym — find libc's true implementations via elfhacks
// ===============================================================

typedef void* (*dlsym_fn_t)(void*, const char*);
typedef void* (*dlvsym_fn_t)(void*, const char*, const char*);

static dlsym_fn_t  s_real_dlsym  = nullptr;
static dlvsym_fn_t s_real_dlvsym = nullptr;
static pthread_once_t s_dl_once  = PTHREAD_ONCE_INIT;

static void resolve_real_dl_once()
{
    // Try libdl.so first (older glibc), fall back to libc.so (glibc 2.34+ folded libdl into libc)
    eh_obj_t obj;
    if (eh_find_obj(&obj, "*libdl.so*") == 0) {
        eh_find_sym(&obj, "dlsym",  (void**)&s_real_dlsym);
        eh_find_sym(&obj, "dlvsym", (void**)&s_real_dlvsym);
        eh_destroy_obj(&obj);
    }
    if (!s_real_dlsym) {
        if (eh_find_obj(&obj, "*libc.so*") == 0) {
            eh_find_sym(&obj, "dlsym",  (void**)&s_real_dlsym);
            eh_find_sym(&obj, "dlvsym", (void**)&s_real_dlvsym);
            eh_destroy_obj(&obj);
        }
    }
    LOG("real_dlsym=%p real_dlvsym=%p",
        (void*)s_real_dlsym, (void*)s_real_dlvsym);
}

static void* real_dlsym(void* handle, const char* name)
{
    pthread_once(&s_dl_once, resolve_real_dl_once);
    return s_real_dlsym ? s_real_dlsym(handle, name) : nullptr;
}

static void* real_dlvsym(void* handle, const char* name, const char* version)
{
    pthread_once(&s_dl_once, resolve_real_dl_once);
    return s_real_dlvsym ? s_real_dlvsym(handle, name, version) : nullptr;
}


// ===============================================================
// Wayland keyboard: what the game gets from its wl_keyboard
// ===============================================================
//
// On X11 the overlay takes the keyboard with a grab. Wayland has none: the keyboard focus belongs to
// the game's window, and the compositor sends its keys to the game's wl_keyboard. What can be done
// from inside the game is to stand between libwayland and the game's listener: the listener the game
// gives to wl_proxy_add_listener() for a wl_keyboard is replaced by ours, which hands the events on
// as they are, except the keys, while the overlay holds the keyboard (at_overlay_wl_keyboard_block)
// The overlay reads the same keys from a wl_keyboard of its own (overlay_input_wayland.c)
//
// A key release is handed on only for a key whose press the game saw, so that nothing stays down in
// the game and nothing is released that was never pressed (the Esc that closes the overlay)

static void* wl_real(const char* name);

namespace {

struct wl_array_head { size_t size; size_t alloc; void* data; };

struct wl_message_layout {
    const char* name;
    const char* signature;
    const void** types;
};

struct wl_interface_layout {
    const char* name;
    int version;
    int method_count;
    const wl_message_layout* methods;
    int event_count;
    const wl_message_layout* events;
};

typedef void (*wl_fn)(void);

static void* wayland_display_for(void* proxy)
{
    using GetDisplay = void* (*)(void*);
    static const auto get_display = reinterpret_cast<GetDisplay>(wl_real("wl_proxy_get_display"));
    return get_display && proxy ? get_display(proxy) : nullptr;
}

struct FractionalScaleCtx {
    void* display;
    void* proxy;
    void* surface;
    void* viewport;
    void* parent_surface;
    void* subsurface;
    void* xdg_surface;
    int window_width, window_height;
    int32_t source_width, source_height;
    wl_fn* original_listener;
    void* original_data;
    uint32_t scale_120;
    int buffer_scale;
    int destination_width;
    int destination_height;
    bool buffer_scale_seen;
    bool source_crop;
    bool used;
};

struct KbCtx {
    KbCtx* next;
    wl_fn* orig;
    void* data;
    void* proxy;
    void* focused_surface;
    struct HeldKey { uint32_t code, serial, time; } held[16];
    int n_held;
};

static std::atomic<int> g_kb_block{0};
static pthread_mutex_t g_kb_lock = PTHREAD_MUTEX_INITIALIZER;
static KbCtx* g_kb_contexts;
static FractionalScaleCtx g_fractional_scale_contexts[32];

static FractionalScaleCtx* fractional_scale_context(void* proxy, bool create)
{
    FractionalScaleCtx* free_slot = nullptr;
    for (FractionalScaleCtx& context : g_fractional_scale_contexts) {
        if (context.used && context.proxy == proxy)
            return &context;
        if (!context.used && !free_slot)
            free_slot = &context;
    }
    return create ? free_slot : nullptr;
}

static FractionalScaleCtx* surface_scale_context(void* surface, bool create)
{
    FractionalScaleCtx* free_slot = nullptr;
    for (FractionalScaleCtx& context : g_fractional_scale_contexts) {
        if (context.used && context.surface == surface)
            return &context;
        if (!context.used && !free_slot)
            free_slot = &context;
    }
    return create ? free_slot : nullptr;
}

static FractionalScaleCtx* viewport_scale_context(void* viewport)
{
    for (FractionalScaleCtx& context : g_fractional_scale_contexts) {
        if (context.used && context.viewport == viewport)
            return &context;
    }
    return nullptr;
}

static void fractional_scale_remove(void* proxy)
{
    pthread_mutex_lock(&g_kb_lock);
    if (auto* context = fractional_scale_context(proxy, false)) {
        // The surface can outlive its fractional scale listener
        context->proxy = nullptr;
        context->original_listener = nullptr;
        context->original_data = nullptr;
        if (!context->surface) *context = {};
    }
    if (FractionalScaleCtx* context = viewport_scale_context(proxy))
        context->viewport = nullptr, context->destination_width = 0,
        context->destination_height = 0, context->source_crop = false;
    for (auto& entry : g_fractional_scale_contexts) {
        if (entry.used && entry.xdg_surface == proxy) {
            entry.xdg_surface = nullptr;
            entry.window_width = entry.window_height = 0;
        }
        if (entry.used && (entry.subsurface == proxy || entry.parent_surface == proxy)) {
            entry.subsurface = nullptr;
            entry.parent_surface = nullptr;
        }
    }
    if (FractionalScaleCtx* context = surface_scale_context(proxy, false))
        *context = {};
    pthread_mutex_unlock(&g_kb_lock);
}

static void fractional_scale_clear(void* display)
{
    pthread_mutex_lock(&g_kb_lock);
    for (auto& context : g_fractional_scale_contexts) {
        if (context.used && context.display == display)
            context = {};
    }
    pthread_mutex_unlock(&g_kb_lock);
}

static void fractional_scale_preferred(void* data, void* proxy, uint32_t scale_120)
{
    using PreferredScaleFn = void (*)(void*, void*, uint32_t);
    FractionalScaleCtx* context = static_cast<FractionalScaleCtx*>(data);
    wl_fn original = nullptr;
    void* original_data = nullptr;
    pthread_mutex_lock(&g_kb_lock);
    if (context && context->used && context->proxy == proxy) {
        context->scale_120 = scale_120;
        hlog("input: fractional scale %u/120 surface=%p", scale_120, context->surface);
        if (context->original_listener)
            original = context->original_listener[0];
        original_data = context->original_data;
    }
    pthread_mutex_unlock(&g_kb_lock);
    if (original)
        reinterpret_cast<PreferredScaleFn>(original)(original_data, proxy, scale_120);
}

static wl_fn g_fractional_scale_listener[] = {
    reinterpret_cast<wl_fn>(fractional_scale_preferred),
};

static uint32_t surface_scale_for(void* surface, unsigned width, unsigned height,
                                  const char** source)
{
    uint32_t scale_120 = 0;
    *source = nullptr;
    pthread_mutex_lock(&g_kb_lock);
    for (unsigned depth = 0; surface && !scale_120 && depth < 32; ++depth) {
        auto* context = surface_scale_context(surface, false);
        if (!context) break;
        surface = context->parent_surface;
        const int buffer_scale = context->buffer_scale_seen ? context->buffer_scale : 1;
        const bool full_source = !context->source_crop ||
            (int64_t(context->source_width) * buffer_scale == int64_t(width) * 256 &&
             int64_t(context->source_height) * buffer_scale == int64_t(height) * 256);
        const bool viewport = context->viewport && context->destination_width > 0 && context->destination_height > 0;
        const int logical_width = viewport ? context->destination_width : context->window_width;
        const int logical_height = viewport ? context->destination_height : context->window_height;
        if (full_source && logical_width > 0 && logical_height > 0) {
            const double scale = double(width) / logical_width;
            const auto candidate = uint32_t(scale * 120.0 + 0.5);
            if (candidate >= 60 && candidate <= 480 &&
                fabs(logical_width * (candidate / 120.0) - width) <= 1.0 &&
                fabs(logical_height * (candidate / 120.0) - height) <= 1.0) {
                scale_120 = candidate;
                *source = viewport ? "surface viewport" : "xdg window geometry";
            }
        }
        if (!scale_120 && context->scale_120 >= 60 && context->scale_120 <= 480) {
            scale_120 = context->scale_120;
            *source = depth ? "parent fractional scale" : "fractional scale";
        }
        if (!scale_120 && context->buffer_scale_seen && context->buffer_scale > 0 &&
            context->buffer_scale <= 4 && (!surface || context->buffer_scale > 1)) {
            scale_120 = (uint32_t)context->buffer_scale * 120;
            *source = "surface buffer scale";
        }
    }
    pthread_mutex_unlock(&g_kb_lock);
    return scale_120;
}

static bool kb_held_has(KbCtx* c, uint32_t key)
{
    for (int i = 0; i < c->n_held; ++i) {
        if (c->held[i].code == key)
            return true;
    }
    return false;
}

static bool kb_held_remove(KbCtx* c, uint32_t key)
{
    for (int i = 0; i < c->n_held; ++i) {
        if (c->held[i].code == key) {
            c->held[i] = c->held[--c->n_held];
            return true;
        }
    }
    return false;
}

typedef void (*kb_keymap_fn)(void*, void*, uint32_t, int32_t, uint32_t);
typedef void (*kb_enter_fn)(void*, void*, uint32_t, void*, void*);
typedef void (*kb_leave_fn)(void*, void*, uint32_t, void*);
typedef void (*kb_key_fn)(void*, void*, uint32_t, uint32_t, uint32_t, uint32_t);
typedef void (*kb_mods_fn)(void*, void*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
typedef void (*kb_repeat_fn)(void*, void*, int32_t, int32_t);

static void kb_keymap(void* d, void* kb, uint32_t format, int32_t fd, uint32_t size)
{
    KbCtx* c = (KbCtx*)d;
    LOG("wl_keyboard.keymap: into the game's listener %p", (void*)c->orig[0]);
    if (c->orig[0]) ((kb_keymap_fn)c->orig[0])(c->data, kb, format, fd, size);
    LOG("wl_keyboard.keymap: back");
}

static void kb_enter(void* d, void* kb, uint32_t serial, void* surface, void* keys)
{
    KbCtx* c = (KbCtx*)d;
    const bool blocked = g_kb_block.load(std::memory_order_relaxed) != 0;
    wl_array_head no_held_keys{};
    // the keys held when the window got the focus are down for the game, if it is told
    pthread_mutex_lock(&g_kb_lock);
    c->proxy = kb;
    c->focused_surface = surface;
    c->n_held = 0;
    if (!blocked && keys) {
        const wl_array_head* a = (const wl_array_head*)keys;
        const uint32_t* k = (const uint32_t*)a->data;
        for (size_t i = 0; a->data && i < a->size / sizeof(uint32_t) && c->n_held < 16; ++i) {
            c->held[c->n_held++] = { k[i], serial, 0 };
        }
    }
    pthread_mutex_unlock(&g_kb_lock);
    if (c->orig[1])
        ((kb_enter_fn)c->orig[1])(c->data, kb, serial, surface, blocked ? &no_held_keys : keys);
}

static void kb_leave(void* d, void* kb, uint32_t serial, void* surface)
{
    KbCtx* c = (KbCtx*)d;
    pthread_mutex_lock(&g_kb_lock);
    c->proxy = kb;
    if (c->focused_surface == surface)
        c->focused_surface = nullptr;
    c->n_held = 0;
    pthread_mutex_unlock(&g_kb_lock);
    if (c->orig[2]) ((kb_leave_fn)c->orig[2])(c->data, kb, serial, surface);
}

static void kb_key(void* d, void* kb, uint32_t serial, uint32_t time, uint32_t key, uint32_t state)
{
    KbCtx* c = (KbCtx*)d;
    bool pass;

    pthread_mutex_lock(&g_kb_lock);
    c->proxy = kb;
    if (state != 0) {   // pressed (or repeated, by compositors that do that)
        pass = !g_kb_block.load(std::memory_order_relaxed);
        if (pass && !kb_held_has(c, key) && c->n_held < 16)
            c->held[c->n_held++] = { key, serial, time };
    } else {
        pass = kb_held_remove(c, key);   // a release of what the game saw pressed, blocked or not
    }
    pthread_mutex_unlock(&g_kb_lock);

    LOG("wl_keyboard.key %u %s: %s the game", key, state ? "down" : "up", pass ? "passed to" : "KEPT from");
    if (pass && c->orig[3]) ((kb_key_fn)c->orig[3])(c->data, kb, serial, time, key, state);
}

static void kb_mods(void* d, void* kb, uint32_t serial, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t group)
{
    KbCtx* c = (KbCtx*)d;
    if (c->orig[4]) ((kb_mods_fn)c->orig[4])(c->data, kb, serial, dep, lat, lock, group);
}

static void kb_repeat(void* d, void* kb, int32_t rate, int32_t delay)
{
    KbCtx* c = (KbCtx*)d;
    if (c->orig[5]) ((kb_repeat_fn)c->orig[5])(c->data, kb, rate, delay);
}

static wl_fn g_kb_listener[6] = {
    (wl_fn)kb_keymap, (wl_fn)kb_enter, (wl_fn)kb_leave, (wl_fn)kb_key, (wl_fn)kb_mods, (wl_fn)kb_repeat,
};

static void release_game_keys_on_block(void)
{
    KbCtx* contexts[128];
    size_t count = 0;
    pthread_mutex_lock(&g_kb_lock);
    for (KbCtx* c = g_kb_contexts; c && count < 128; c = c->next) {
        contexts[count++] = c;
    }
    pthread_mutex_unlock(&g_kb_lock);

    for (size_t i = 0; i < count; ++i) {
        KbCtx* c = contexts[i];
        KbCtx::HeldKey held[16];
        int n = 0;
        pthread_mutex_lock(&g_kb_lock);
        n = c->n_held;
        memcpy(held, c->held, (size_t)n * sizeof(held[0]));
        c->n_held = 0;
        pthread_mutex_unlock(&g_kb_lock);

        if (!c->orig[3]) continue;
        for (int j = 0; j < n; ++j) {
            ((kb_key_fn)c->orig[3])(c->data, c->proxy, held[j].serial, held[j].time,
                                    held[j].code, 0 /* released */);
        }
        if (n) LOG("wl_keyboard: released %d game-held key(s) as overlay took input", n);
    }
}


// ===============================================================
// Wayland pointer listeners
// ===============================================================

// While the overlay holds the mouse the game's pointer gets nothing: it is told the pointer left (once,
// with the buttons it holds let go of), and told it came back (with where it is) when it is given
// back. What the compositor sends the game's wl_pointer meanwhile is kept track of here, so that the
// game is told the truth on its return. The overlay reads the pointer from a wl_pointer of its own

static std::atomic<int> g_ptr_block{0};
static std::atomic<int> g_ptr_locked{0};   // the game holds the pointer locked (a zwp_locked_pointer_v1 that said "locked")

struct PtrCtx {
    PtrCtx* next;
    wl_fn* orig;
    void* data;
    void* proxy;
    unsigned refs;
    bool removed;
    bool destroy_complete;
    // what the compositor says
    bool real_inside;
    void* surface;
    uint32_t serial;
    uint32_t enter_serial;
    int32_t sx, sy;      // wl_fixed_t
    // what the game was told
    bool game_inside;
    uint32_t held[8];    // buttons the game saw go down
    int n_held;
};

static PtrCtx* g_ptr_contexts;

static void unpin_pointer_context(PtrCtx* context)
{
    bool release = false;
    pthread_mutex_lock(&g_kb_lock);
    if (context->refs > 0)
        --context->refs;
    release = context->removed && context->destroy_complete && context->refs == 0;
    pthread_mutex_unlock(&g_kb_lock);
    if (release)
        std::free(context);
}

static size_t pin_pointer_contexts(PtrCtx** contexts, size_t capacity)
{
    size_t count = 0;
    pthread_mutex_lock(&g_kb_lock);
    for (PtrCtx* context = g_ptr_contexts; context && count < capacity; context = context->next) {
        ++context->refs;
        contexts[count++] = context;
    }
    pthread_mutex_unlock(&g_kb_lock);
    return count;
}

static PtrCtx* pointer_contexts_for_destroy(void* proxy)
{
    PtrCtx* removed = nullptr;
    pthread_mutex_lock(&g_kb_lock);
    PtrCtx** link = &g_ptr_contexts;
    while (*link) {
        PtrCtx* context = *link;
        if (context->proxy == proxy) {
            *link = context->next;
            context->removed = true;
            context->next = removed;
            removed = context;
        } else {
            if (context->surface == proxy) {
                context->surface = nullptr;
                context->real_inside = false;
                context->game_inside = false;
                context->n_held = 0;
            }
            link = &context->next;
        }
    }
    pthread_mutex_unlock(&g_kb_lock);
    return removed;
}

static void free_pointer_contexts(PtrCtx* contexts)
{
    while (contexts) {
        PtrCtx* next = contexts->next;
        bool release = false;
        pthread_mutex_lock(&g_kb_lock);
        contexts->destroy_complete = true;
        release = contexts->refs == 0;
        if (!release)
            contexts->next = nullptr;
        pthread_mutex_unlock(&g_kb_lock);
        if (release)
            std::free(contexts);
        contexts = next;
    }
}


typedef void (*ptr_enter_fn)(void*, void*, uint32_t, void*, int32_t, int32_t);
typedef void (*ptr_leave_fn)(void*, void*, uint32_t, void*);
typedef void (*ptr_motion_fn)(void*, void*, uint32_t, int32_t, int32_t);
typedef void (*ptr_button_fn)(void*, void*, uint32_t, uint32_t, uint32_t, uint32_t);
typedef void (*ptr_frame_fn)(void*, void*);

static bool ptr_blocked() { return g_ptr_block.load(std::memory_order_relaxed) != 0; }

// wl_pointer.frame exists from version 5; a game that does not know it gets none
static void ptr_frame(PtrCtx* c)
{
    typedef uint32_t (*ver_fn)(void*);
    static std::atomic<void*> s_ver{nullptr};
    ver_fn ver = (ver_fn)s_ver.load(std::memory_order_acquire);
    if (!ver) {
        ver = (ver_fn)wl_real("wl_proxy_get_version");
        if (ver) s_ver.store((void*)ver, std::memory_order_release);
    }
    if (ver && ver(c->proxy) >= 5 && c->orig[5])
        ((ptr_frame_fn)c->orig[5])(c->data, c->proxy);
}

// The game is told the pointer left: after the buttons it holds are let go of
static void ptr_game_leave(PtrCtx* c)
{
    uint32_t buttons[8];
    int n;
    uint32_t serial;
    void* surface;
    pthread_mutex_lock(&g_kb_lock);
    if (!c->game_inside) { pthread_mutex_unlock(&g_kb_lock); return; }
    c->game_inside = false;
    n = c->n_held;
    memcpy(buttons, c->held, sizeof(buttons));
    c->n_held = 0;
    serial = c->serial;
    surface = c->surface;
    pthread_mutex_unlock(&g_kb_lock);

    for (int i = 0; i < n; ++i) {
        if (c->orig[3])
            ((ptr_button_fn)c->orig[3])(c->data, c->proxy, serial, 0, buttons[i], 0);
    }
    if (n) ptr_frame(c);
    if (c->orig[1]) ((ptr_leave_fn)c->orig[1])(c->data, c->proxy, serial, surface);
    ptr_frame(c);
}

static void ptr_game_release_buttons(PtrCtx* c)
{
    uint32_t buttons[8];
    int n;
    uint32_t serial;
    pthread_mutex_lock(&g_kb_lock);
    n = c->n_held;
    memcpy(buttons, c->held, sizeof(buttons));
    c->n_held = 0;
    serial = c->serial;
    pthread_mutex_unlock(&g_kb_lock);

    for (int i = 0; i < n; ++i) {
        if (c->orig[3])
            ((ptr_button_fn)c->orig[3])(c->data, c->proxy, serial, 0, buttons[i], 0);
    }
    if (n)
        ptr_frame(c);
}

// The game is told the pointer is here, where it really is
static void ptr_game_enter(PtrCtx* c)
{
    uint32_t serial;
    void* surface;
    int32_t sx, sy;
    pthread_mutex_lock(&g_kb_lock);
    if (c->game_inside || !c->real_inside || !c->surface) { pthread_mutex_unlock(&g_kb_lock); return; }
    c->game_inside = true;
    serial = c->enter_serial; surface = c->surface; sx = c->sx; sy = c->sy;
    pthread_mutex_unlock(&g_kb_lock);

    LOG("wl_pointer: the game is told the pointer is back");
    if (c->orig[0]) ((ptr_enter_fn)c->orig[0])(c->data, c->proxy, serial, surface, sx, sy);
    ptr_frame(c);
}

static void pt_enter(void* d, void* p, uint32_t serial, void* surface, int32_t sx, int32_t sy)
{
    PtrCtx* c = (PtrCtx*)d;
    pthread_mutex_lock(&g_kb_lock);
    c->real_inside = true; c->surface = surface; c->serial = serial;
    c->enter_serial = serial; c->sx = sx; c->sy = sy;
    pthread_mutex_unlock(&g_kb_lock);
    if (ptr_blocked()) return;                 // the game hears of it when it gets the pointer back
    pthread_mutex_lock(&g_kb_lock);
    c->game_inside = true;
    pthread_mutex_unlock(&g_kb_lock);
    if (c->orig[0]) ((ptr_enter_fn)c->orig[0])(c->data, p, serial, surface, sx, sy);
}

static void pt_leave(void* d, void*, uint32_t serial, void*)
{
    PtrCtx* c = (PtrCtx*)d;
    bool tell;
    pthread_mutex_lock(&g_kb_lock);
    c->real_inside = false;
    c->serial = serial;
    tell = c->game_inside;
    pthread_mutex_unlock(&g_kb_lock);
    if (tell) ptr_game_leave(c);               // lets go of its buttons first, then tells it
}

static void pt_motion(void* d, void* p, uint32_t time, int32_t sx, int32_t sy)
{
    PtrCtx* c = (PtrCtx*)d;
    g_ptr_locked.store(0, std::memory_order_relaxed);   // a locked pointer sends no motion: it is free
    pthread_mutex_lock(&g_kb_lock);
    c->real_inside = true; c->sx = sx; c->sy = sy;
    pthread_mutex_unlock(&g_kb_lock);
    if (ptr_blocked())
        return;
    ptr_game_enter(c);
    if (c->orig[2]) ((ptr_motion_fn)c->orig[2])(c->data, p, time, sx, sy);
}

static void pt_button(void* d, void* p, uint32_t serial, uint32_t time, uint32_t button, uint32_t state)
{
    PtrCtx* c = (PtrCtx*)d;
    bool pass;
    pthread_mutex_lock(&g_kb_lock);
    c->serial = serial;
    if (state != 0) {
        pass = !ptr_blocked();
        if (pass && c->n_held < 8) c->held[c->n_held++] = button;
    } else {
        pass = false;                          // a release of what the game saw pressed, blocked or not
        for (int i = 0; i < c->n_held; ++i) {
            if (c->held[i] == button) { c->held[i] = c->held[--c->n_held]; pass = true; break; }
        }
    }
    pthread_mutex_unlock(&g_kb_lock);
    if (!pass)
        return;
    if (state != 0) ptr_game_enter(c);
    if (c->orig[3]) ((ptr_button_fn)c->orig[3])(c->data, p, serial, time, button, state);
}

// axis (4), axis_source (6), axis_stop (7), axis_discrete (8), axis_value120 (9), axis_relative_direction (10)
// all go on, or none does; their arguments are not looked at, so they are handed on as the words they are
static void pt_axis(void* d, void* p, uint32_t a, uint32_t b, uint32_t cc)
{
    PtrCtx* c = (PtrCtx*)d;
    if (ptr_blocked())
        return;
    ptr_game_enter(c);
    if (c->orig[4]) ((void (*)(void*, void*, uint32_t, uint32_t, uint32_t))c->orig[4])(c->data, p, a, b, cc);
}
static void pt_axis_source(void* d, void* p, uint32_t src)
{
    PtrCtx* c = (PtrCtx*)d;
    if (ptr_blocked()) return;
    if (c->orig[6]) ((void (*)(void*, void*, uint32_t))c->orig[6])(c->data, p, src);
}
static void pt_axis_stop(void* d, void* p, uint32_t time, uint32_t axis)
{
    PtrCtx* c = (PtrCtx*)d;
    if (ptr_blocked()) return;
    if (c->orig[7]) ((void (*)(void*, void*, uint32_t, uint32_t))c->orig[7])(c->data, p, time, axis);
}
static void pt_axis_discrete(void* d, void* p, uint32_t axis, int32_t v)
{
    PtrCtx* c = (PtrCtx*)d;
    if (ptr_blocked()) return;
    if (c->orig[8]) ((void (*)(void*, void*, uint32_t, int32_t))c->orig[8])(c->data, p, axis, v);
}
static void pt_axis_value120(void* d, void* p, uint32_t axis, int32_t v)
{
    PtrCtx* c = (PtrCtx*)d;
    if (ptr_blocked()) return;
    if (c->orig[9]) ((void (*)(void*, void*, uint32_t, int32_t))c->orig[9])(c->data, p, axis, v);
}
static void pt_axis_dir(void* d, void* p, uint32_t axis, uint32_t dir)
{
    PtrCtx* c = (PtrCtx*)d;
    if (ptr_blocked()) return;
    if (c->orig[10]) ((void (*)(void*, void*, uint32_t, uint32_t))c->orig[10])(c->data, p, axis, dir);
}

static void pt_frame(void* d, void* p)
{
    PtrCtx* c = (PtrCtx*)d;
    bool inside;
    pthread_mutex_lock(&g_kb_lock);
    inside = c->game_inside;
    pthread_mutex_unlock(&g_kb_lock);
    if (ptr_blocked() || !inside) return;      // the frame that belongs to what was kept goes with it
    if (c->orig[5]) ((ptr_frame_fn)c->orig[5])(c->data, p);
}

static wl_fn g_ptr_listener[11] = {
    (wl_fn)pt_enter, (wl_fn)pt_leave, (wl_fn)pt_motion, (wl_fn)pt_button, (wl_fn)pt_axis, (wl_fn)pt_frame,
    (wl_fn)pt_axis_source, (wl_fn)pt_axis_stop, (wl_fn)pt_axis_discrete, (wl_fn)pt_axis_value120, (wl_fn)pt_axis_dir,
};

static void release_game_pointer_on_block(void)
{
    PtrCtx* contexts[128];
    const size_t count = pin_pointer_contexts(contexts, 128);
    for (size_t i = 0; i < count; ++i) {
        PtrCtx* context = contexts[i];
        pthread_mutex_lock(&g_kb_lock);
        const bool active = !context->removed;
        pthread_mutex_unlock(&g_kb_lock);
        if (active)
            ptr_game_release_buttons(context);
        unpin_pointer_context(context);
    }
}

static void restore_game_pointer_on_unblock(void)
{
    PtrCtx* contexts[128];
    const size_t count = pin_pointer_contexts(contexts, 128);

    for (size_t i = 0; i < count; ++i) {
        PtrCtx* c = contexts[i];
        const bool locked = g_ptr_locked.load(std::memory_order_relaxed) != 0;
        bool was_inside = false;
        bool replay = false;
        uint32_t serial;
        void* surface;
        int32_t sx, sy;

        pthread_mutex_lock(&g_kb_lock);
        if (!c->removed && c->real_inside && c->surface) {
            replay = true;
            was_inside = c->game_inside;
            c->game_inside = true;
            serial = c->enter_serial;
            surface = c->surface;
            sx = c->sx;
            sy = c->sy;
        }
        pthread_mutex_unlock(&g_kb_lock);

        if (replay && !(locked && was_inside)) {
            if (c->orig[0])
                ((ptr_enter_fn)c->orig[0])(c->data, c->proxy, serial, surface, sx, sy);
            ptr_frame(c);
        }
        unpin_pointer_context(c);
    }
}

// zwp_relative_pointer_v1.relative_motion: what a game that has the pointer locked looks around with
struct RelCtx { wl_fn* orig; void* data; };
static void rel_motion(void* d, void* p, uint32_t hi, uint32_t lo, int32_t dx, int32_t dy, int32_t udx, int32_t udy)
{
    RelCtx* c = (RelCtx*)d;
    if (ptr_blocked()) return;
    if (c->orig[0])
        ((void (*)(void*, void*, uint32_t, uint32_t, int32_t, int32_t, int32_t, int32_t))c->orig[0])(c->data, p, hi, lo, dx, dy, udx, udy);
}
static wl_fn g_rel_listener[1] = { (wl_fn)rel_motion };

// zwp_locked_pointer_v1: locked (0), unlocked (1); only noted, the game gets both as they are
struct LockCtx { wl_fn* orig; void* data; };
static void lk_locked(void* d, void* p)
{
    LockCtx* c = (LockCtx*)d;
    g_ptr_locked.store(1, std::memory_order_relaxed);
    LOG("zwp_locked_pointer_v1: locked");
    if (c->orig[0]) ((void (*)(void*, void*))c->orig[0])(c->data, p);
}
static void lk_unlocked(void* d, void* p)
{
    LockCtx* c = (LockCtx*)d;
    g_ptr_locked.store(0, std::memory_order_relaxed);
    LOG("zwp_locked_pointer_v1: unlocked");
    if (c->orig[1]) ((void (*)(void*, void*))c->orig[1])(c->data, p);
}
static wl_fn g_lock_listener[2] = { (wl_fn)lk_locked, (wl_fn)lk_unlocked };


} // namespace

// The overlay holds the keyboard (1) or gives it back (0)
EXPORT int at_overlay_wl_keyboard_has_focus(void* surface)
{
    if (!surface)
        return 0;

    pthread_mutex_lock(&g_kb_lock);
    bool focused = false;
    for (const KbCtx* context = g_kb_contexts; context; context = context->next) {
        if (context->focused_surface == surface) {
            focused = true;
            break;
        }
    }
    pthread_mutex_unlock(&g_kb_lock);
    return focused;
}

EXPORT int at_overlay_wl_input_ready(void)
{
    pthread_mutex_lock(&g_kb_lock);
    bool focused = false;
    for (const KbCtx* context = g_kb_contexts; context; context = context->next) {
        if (context->focused_surface) {
            focused = true;
            break;
        }
    }

    bool button_held = false;
    for (const PtrCtx* context = g_ptr_contexts; context; context = context->next) {
        if (!context->removed && context->n_held) {
            button_held = true;
            break;
        }
    }
    pthread_mutex_unlock(&g_kb_lock);
    return focused && !button_held;
}

EXPORT void at_overlay_wl_keyboard_block(int on)
{
    const int previous = g_kb_block.exchange(on ? 1 : 0, std::memory_order_relaxed);
    if (on && !previous)
        release_game_keys_on_block();
}

// The real libwayland function. RTLD_NEXT is asked first; where that finds nothing (it depends on the
// loader's idea of who the caller is), the library that is already in the process is asked by name,
// which needs no caller. A miss is not remembered: the next call tries again
static void* wl_real(const char* name)
{
    // AT_OVERLAY_DEBUG_NO_WL_REAL: the lookup finds nothing at all (to see what that does to a game)
    if (std::getenv("AT_OVERLAY_DEBUG_NO_WL_REAL")) return nullptr;
    // AT_OVERLAY_DEBUG_NO_NEXT: pretend RTLD_NEXT finds nothing (tests the by-name way)
    void* p = std::getenv("AT_OVERLAY_DEBUG_NO_NEXT") ? nullptr : real_dlsym(RTLD_NEXT, name);
    if (!p) {
        void* h = dlopen("libwayland-client.so.0", RTLD_LAZY | RTLD_NOLOAD);
        if (h) {
            p = real_dlsym(h, name);
            dlclose(h);   // only the reference NOLOAD took; the game's own stays
        }
    }
    return p;
}

EXPORT void at_overlay_wl_register_disconnect_callback(WlDisconnectCallback callback)
{
    if (!callback)
        return;

    pthread_mutex_lock(&g_wl_disconnect_mutex);
    for (size_t i = 0; i < g_wl_disconnect_callback_count; ++i) {
        if (g_wl_disconnect_callbacks[i] == callback) {
            pthread_mutex_unlock(&g_wl_disconnect_mutex);
            return;
        }
    }
    if (g_wl_disconnect_callback_count < sizeof(g_wl_disconnect_callbacks) / sizeof(g_wl_disconnect_callbacks[0]))
        g_wl_disconnect_callbacks[g_wl_disconnect_callback_count++] = callback;
    pthread_mutex_unlock(&g_wl_disconnect_mutex);
}

EXPORT void at_overlay_wl_unregister_disconnect_callback(WlDisconnectCallback callback)
{
    // Wait for any snapshot containing this callback before its library unloads
    pthread_mutex_lock(&g_wl_dispatch_mutex);
    pthread_mutex_lock(&g_wl_disconnect_mutex);
    for (size_t i = 0; i < g_wl_disconnect_callback_count; ++i) {
        if (g_wl_disconnect_callbacks[i] == callback) {
            g_wl_disconnect_callbacks[i] = g_wl_disconnect_callbacks[--g_wl_disconnect_callback_count];
            break;
        }
    }
    pthread_mutex_unlock(&g_wl_disconnect_mutex);
    pthread_mutex_unlock(&g_wl_dispatch_mutex);
}

EXPORT uint32_t at_overlay_wl_surface_color_space(void* surface)
{
    return WaylandColor::colorSpace(surface);
}

EXPORT uint32_t at_overlay_wl_surface_scale_120(void* surface, unsigned width, unsigned height)
{
    const char* source = nullptr;
    const uint32_t scale_120 = surface_scale_for(surface, width, height, &source);
    static thread_local uint32_t last_scale = UINT32_MAX;
    if (last_scale != scale_120) {
        last_scale = scale_120;
        hlog("input: Wayland surface %p scale %u/120 from %s", surface, scale_120,
             source ? source : "unknown");
    }
    return scale_120;
}

static void* track_wayland_request(void* proxy, uint32_t opcode, uint32_t flags,
                                   const wl_interface_layout* object_interface,
                                   const wl_message_layout& message,
                                   const wl_argument_layout* args, uint32_t argument_count,
                                   void* result)
{
    const char* interface_name = object_interface->name;
    if (!interface_name || !message.name) return result;
    if (std::strncmp(interface_name, "wp_color_", 9) == 0 ||
        std::strcmp(interface_name, "wp_image_description_creator_params_v1") == 0)
        WaylandColor::request(proxy, interface_name, message.name, args, argument_count,
                              result, result ? wayland_display_for(result) : nullptr);

    const bool fractional_create = std::strcmp(interface_name, "wp_fractional_scale_manager_v1") == 0 &&
                                   std::strcmp(message.name, "get_fractional_scale") == 0;
    const bool viewport_create = std::strcmp(interface_name, "wp_viewporter") == 0 &&
                                 std::strcmp(message.name, "get_viewport") == 0;
    const bool xdg_create = std::strcmp(interface_name, "xdg_wm_base") == 0 &&
                            std::strcmp(message.name, "get_xdg_surface") == 0;

    if ((fractional_create || viewport_create || xdg_create) && result && argument_count == 2 && args[1].o) {
        void* surface = args[1].o;
        void* display = wayland_display_for(surface);
        pthread_mutex_lock(&g_kb_lock);
        if (auto* context = surface_scale_context(surface, true)) {
            if (!context->used) *context = {};
            context->surface = surface;
            context->display = display;
            context->used = true;
            if (fractional_create) context->proxy = result;
            if (viewport_create) context->viewport = result;
            if (xdg_create) context->xdg_surface = result;
        }
        pthread_mutex_unlock(&g_kb_lock);
        hlog("input: %s surface=%p object=%p display=%p", message.name, surface, result, display);
    } else if (std::strcmp(interface_name, "xdg_surface") == 0 && std::strcmp(message.name, "set_window_geometry") == 0 && argument_count == 4) {
        pthread_mutex_lock(&g_kb_lock);
        for (auto& entry : g_fractional_scale_contexts) {
            if (!entry.used || entry.xdg_surface != proxy) continue;
            entry.window_width = args[2].i;
            entry.window_height = args[3].i;
            break;
        }
        pthread_mutex_unlock(&g_kb_lock);
    } else if (interface_name && std::strcmp(interface_name, "wl_subcompositor") == 0 &&
        message.name && std::strcmp(message.name, "get_subsurface") == 0 && result && argument_count == 3) {
        void* display = wayland_display_for(args[1].o);
        pthread_mutex_lock(&g_kb_lock);
        if (auto* context = surface_scale_context(args[1].o, true)) {
            if (!context->used) *context = {};
            if (!context->display) context->display = display;
            context->used = true;
            context->surface = args[1].o;
            context->parent_surface = args[2].o;
            context->subsurface = result;
        }
        pthread_mutex_unlock(&g_kb_lock);
    } else if (interface_name && std::strcmp(interface_name, "wl_surface") == 0 &&
        message.name && std::strcmp(message.name, "set_buffer_scale") == 0 && argument_count == 1) {
        void* display = wayland_display_for(proxy);
        pthread_mutex_lock(&g_kb_lock);
        if (FractionalScaleCtx* context = surface_scale_context(proxy, true)) {
            if (!context->used)
                *context = {};
            context->surface = proxy;
            context->buffer_scale = args[0].i;
            context->buffer_scale_seen = true;
            if (!context->display) context->display = display;
            context->used = true;
        }
        pthread_mutex_unlock(&g_kb_lock);
    } else if (interface_name && std::strcmp(interface_name, "wp_viewport") == 0 && message.name) {
        pthread_mutex_lock(&g_kb_lock);
        if (FractionalScaleCtx* context = viewport_scale_context(proxy)) {
            if (std::strcmp(message.name, "set_destination") == 0 && argument_count == 2) {
                context->destination_width = args[0].i;
                context->destination_height = args[1].i;
                hlog("input: viewport surface=%p destination=%dx%d", context->surface, args[0].i, args[1].i);
            } else if (std::strcmp(message.name, "set_source") == 0 && argument_count == 4) {
                context->source_width = args[0].f == 0 ? args[2].f : 0;
                context->source_height = args[1].f == 0 ? args[3].f : 0;
                const int32_t unset = -256;
                context->source_crop = args[0].f != unset || args[1].f != unset ||
                                       args[2].f != unset || args[3].f != unset;
            }
        }
        pthread_mutex_unlock(&g_kb_lock);
    }
    if (flags & 1u) {
        WaylandColor::remove(proxy);
        fractional_scale_remove(proxy);
    }
    return result;
}

EXPORT void* wl_proxy_marshal_flags(void* proxy, uint32_t opcode, const void* new_interface,
                                    uint32_t version, uint32_t flags, ...)
{
    using InterfaceFn = const wl_interface_layout* (*)(void*);
    using MarshalArrayFn = void* (*)(void*, uint32_t, const void*, uint32_t, uint32_t,
                                     wl_argument_layout*);
    static std::atomic<void*> interface_cache{nullptr};
    static std::atomic<void*> marshal_array_cache{nullptr};

    InterfaceFn get_interface = reinterpret_cast<InterfaceFn>(interface_cache.load(std::memory_order_acquire));
    if (!get_interface) {
        get_interface = reinterpret_cast<InterfaceFn>(wl_real("wl_proxy_get_interface"));
        if (get_interface)
            interface_cache.store(reinterpret_cast<void*>(get_interface), std::memory_order_release);
    }
    MarshalArrayFn marshal_array = reinterpret_cast<MarshalArrayFn>(marshal_array_cache.load(std::memory_order_acquire));
    if (!marshal_array) {
        marshal_array = reinterpret_cast<MarshalArrayFn>(wl_real("wl_proxy_marshal_array_flags"));
        if (marshal_array)
            marshal_array_cache.store(reinterpret_cast<void*>(marshal_array), std::memory_order_release);
    }
    if (!get_interface || !marshal_array)
        return nullptr;

    const wl_interface_layout* object_interface = get_interface(proxy);
    if (!object_interface || opcode >= static_cast<uint32_t>(object_interface->method_count) ||
        !object_interface->methods)
        return nullptr;

    const wl_message_layout& message = object_interface->methods[opcode];
    wl_argument_layout args[32]{};
    uint32_t argument_count = 0;
    va_list values;
    va_start(values, flags);
    for (const char* format = message.signature; *format; ++format) {
        if (*format >= '0' && *format <= '9')
            continue;
        if (*format == '?')
            continue;
        if (argument_count == sizeof(args) / sizeof(args[0])) {
            va_end(values);
            return nullptr;
        }
        wl_argument_layout& arg = args[argument_count++];
        switch (*format) {
        case 'i': arg.i = va_arg(values, int32_t); break;
        case 'u': arg.u = va_arg(values, uint32_t); break;
        case 'f': arg.f = va_arg(values, int32_t); break;
        case 's': arg.s = va_arg(values, const char*); break;
        case 'o':
        case 'n': arg.o = va_arg(values, void*); break;
        case 'a': arg.a = va_arg(values, void*); break;
        case 'h': arg.h = va_arg(values, int32_t); break;
        default:
            va_end(values);
            return nullptr;
        }
    }
    va_end(values);

    void* result = marshal_array(proxy, opcode, new_interface, version, flags, args);
    return track_wayland_request(proxy, opcode, flags, object_interface, message,
                                 args, argument_count, result);
}

EXPORT void* wl_proxy_marshal_array_flags(void* proxy, uint32_t opcode, const void* new_interface,
                                          uint32_t version, uint32_t flags, wl_argument_layout* args)
{
    using InterfaceFn = const wl_interface_layout* (*)(void*);
    using MarshalFn = void* (*)(void*, uint32_t, const void*, uint32_t, uint32_t, wl_argument_layout*);
    static const auto real = reinterpret_cast<MarshalFn>(wl_real("wl_proxy_marshal_array_flags"));
    static const auto get_interface = reinterpret_cast<InterfaceFn>(wl_real("wl_proxy_get_interface"));
    if (!real)
        return nullptr;

    const wl_interface_layout* iface = get_interface ? get_interface(proxy) : nullptr;
    const wl_message_layout* message = iface && iface->methods &&
        opcode < static_cast<uint32_t>(iface->method_count) ? &iface->methods[opcode] : nullptr;
    void* result = real(proxy, opcode, new_interface, version, flags, args);
    if (!message)
        return result;

    uint32_t count = 0;
    for (const char* c = message->signature; c && *c; ++c) {
        if ((*c < '0' || *c > '9') && *c != '?')
            ++count;
    }
    return track_wayland_request(proxy, opcode, flags, iface, *message, args, count, result);
}

EXPORT void wl_proxy_destroy(void* proxy)
{
    using DestroyFn = void (*)(void*);
    static std::atomic<void*> cache{nullptr};
    DestroyFn real = reinterpret_cast<DestroyFn>(cache.load(std::memory_order_acquire));
    if (!real) {
        real = reinterpret_cast<DestroyFn>(wl_real("wl_proxy_destroy"));
        if (!real || real == &wl_proxy_destroy)
            return;
        cache.store(reinterpret_cast<void*>(real), std::memory_order_release);
    }

    PtrCtx* removed = pointer_contexts_for_destroy(proxy);
    WaylandColor::remove(proxy);
    fractional_scale_remove(proxy);
    real(proxy);
    free_pointer_contexts(removed);
}

EXPORT void wl_display_disconnect(void* display)
{
    using DisconnectFn = void (*)(void*);
    static std::atomic<void*> cache{nullptr};
    DisconnectFn real = reinterpret_cast<DisconnectFn>(cache.load(std::memory_order_acquire));
    if (!real) {
        real = reinterpret_cast<DisconnectFn>(wl_real("wl_display_disconnect"));
        if (!real || real == &wl_display_disconnect) {
            LOG("wl_display_disconnect: real function was not found");
            return;
        }
        cache.store(reinterpret_cast<void*>(real), std::memory_order_release);
    }

    pthread_mutex_lock(&g_wl_dispatch_mutex);
    WlDisconnectCallback callbacks[8];
    size_t callback_count;
    pthread_mutex_lock(&g_wl_disconnect_mutex);
    callback_count = g_wl_disconnect_callback_count;
    std::memcpy(callbacks, g_wl_disconnect_callbacks, callback_count * sizeof(callbacks[0]));
    pthread_mutex_unlock(&g_wl_disconnect_mutex);

    for (size_t i = 0; i < callback_count; ++i)
        callbacks[i](display);
    pthread_mutex_unlock(&g_wl_dispatch_mutex);
    WaylandColor::clear(display);
    fractional_scale_clear(display);
    real(display);
}

// The overlay holds the mouse (1) or gives it back (0)
EXPORT void at_overlay_wl_pointer_block(int on)
{
    const int previous = g_ptr_block.exchange(on ? 1 : 0, std::memory_order_relaxed);
    if (on && !previous)
        release_game_pointer_on_block();
    else if (!on && previous)
        restore_game_pointer_on_unblock();
}

EXPORT int wl_proxy_add_listener(void* proxy, wl_fn* implementation, void* data)
{
    typedef int (*add_fn)(void*, wl_fn*, void*);
    typedef const char* (*class_fn)(void*);
    static std::atomic<void*> s_add{nullptr};
    static std::atomic<void*> s_class{nullptr};

    add_fn real_add = (add_fn)s_add.load(std::memory_order_acquire);
    if (!real_add) {
        real_add = (add_fn)wl_real("wl_proxy_add_listener");
        if (real_add == (add_fn)&wl_proxy_add_listener)   // never ourselves
            real_add = nullptr;
        if (real_add) {
            s_add.store((void*)real_add, std::memory_order_release);
            LOG("wl_proxy_add_listener: the real one is at %p", (void*)real_add);
        } else {
            LOG("wl_proxy_add_listener: the real function was not found, the call fails");
            return -1;
        }
    }

    if (!implementation) {
        const int r = real_add(proxy, implementation, data);
        LOG("wl_proxy_add_listener(%p) left alone -> %d", proxy, r);
        return r;
    }

    class_fn real_class = (class_fn)s_class.load(std::memory_order_acquire);
    if (!real_class) {
        real_class = (class_fn)wl_real("wl_proxy_get_class");
        if (real_class)
            s_class.store((void*)real_class, std::memory_order_release);
    }

    // not a keyboard, or not known to be one: the listener is the game's own, untouched
    const char* cls = real_class ? real_class(proxy) : nullptr;
    if (cls && std::strcmp(cls, "wp_fractional_scale_v1") == 0) {
        void* display = wayland_display_for(proxy);
        pthread_mutex_lock(&g_kb_lock);
        FractionalScaleCtx* context = fractional_scale_context(proxy, true);
        if (context) {
            if (!context->used)
                *context = {};
            context->proxy = proxy;
            context->original_listener = implementation;
            context->original_data = data;
            if (!context->display) context->display = display;
            context->used = true;
        }
        pthread_mutex_unlock(&g_kb_lock);
        if (!context)
            return real_add(proxy, implementation, data);

        const int r = real_add(proxy, g_fractional_scale_listener, context);
        if (r != 0) {
            pthread_mutex_lock(&g_kb_lock);
            context->original_listener = nullptr;
            context->original_data = nullptr;
            pthread_mutex_unlock(&g_kb_lock);
        }
        return r;
    }

    if (g_kb_hook_off.load(std::memory_order_relaxed)) {
        const int r = real_add(proxy, implementation, data);
        LOG("wl_proxy_add_listener(%p) left alone -> %d", proxy, r);
        return r;
    }

    if (cls && std::strcmp(cls, "wl_keyboard") == 0) {
        KbCtx* c = (KbCtx*)std::calloc(1, sizeof(KbCtx));
        if (c) {
            LOG("wl_proxy_add_listener: a wl_keyboard listener %p is replaced", (void*)implementation);
            c->orig = implementation;
            c->data = data;
            pthread_mutex_lock(&g_kb_lock);
            c->next = g_kb_contexts;
            g_kb_contexts = c;
            pthread_mutex_unlock(&g_kb_lock);
            const int r = real_add(proxy, g_kb_listener, c);
            if (r != 0) {
                // refused (a listener is there already): ours is not in use, the game's call stands as it was
                LOG("wl_proxy_add_listener: refused, the keyboard listener stays the game's");
                pthread_mutex_lock(&g_kb_lock);
                KbCtx** link = &g_kb_contexts;
                while (*link && *link != c) link = &(*link)->next;
                if (*link) *link = c->next;
                pthread_mutex_unlock(&g_kb_lock);
                std::free(c);
            }
            return r;
        }
    }
    if (cls && std::strcmp(cls, "wl_pointer") == 0) {
        PtrCtx* c = (PtrCtx*)std::calloc(1, sizeof(PtrCtx));
        if (c) {
            LOG("wl_proxy_add_listener: a wl_pointer listener %p is replaced", (void*)implementation);
            c->orig = implementation;
            c->data = data;
            c->proxy = proxy;
            pthread_mutex_lock(&g_kb_lock);
            c->next = g_ptr_contexts;
            g_ptr_contexts = c;
            pthread_mutex_unlock(&g_kb_lock);
            const int r = real_add(proxy, g_ptr_listener, c);
            if (r != 0) {
                pthread_mutex_lock(&g_kb_lock);
                PtrCtx** link = &g_ptr_contexts;
                while (*link && *link != c) link = &(*link)->next;
                if (*link) *link = c->next;
                pthread_mutex_unlock(&g_kb_lock);
                std::free(c);
            }
            return r;
        }
    }
    if (cls && std::strcmp(cls, "zwp_relative_pointer_v1") == 0) {
        RelCtx* c = (RelCtx*)std::calloc(1, sizeof(RelCtx));
        if (c) {
            LOG("wl_proxy_add_listener: a zwp_relative_pointer_v1 listener is replaced");
            c->orig = implementation;
            c->data = data;
            const int r = real_add(proxy, g_rel_listener, c);
            if (r != 0) std::free(c);
            return r;
        }
    }
    if (cls && std::strcmp(cls, "zwp_locked_pointer_v1") == 0) {
        LockCtx* c = (LockCtx*)std::calloc(1, sizeof(LockCtx));
        if (c) {
            LOG("wl_proxy_add_listener: a zwp_locked_pointer_v1 listener is watched");
            c->orig = implementation;
            c->data = data;
            const int r = real_add(proxy, g_lock_listener, c);
            if (r != 0) std::free(c);
            return r;
        }
    }
    const int r = real_add(proxy, implementation, data);
    LOG("wl_proxy_add_listener(%p, %s) -> %d", proxy, cls ? cls : "?", r);
    return r;
}


// ===============================================================
// X11 / XWayland: the raw mouse input of a game (XInput2)
// ===============================================================
//
// The grab the overlay takes of the pointer keeps the game from the pointer's events, but not from its
// RAW events (XI_RawMotion, XI_RawButtonPress...): the server sends those to every client that asked for
// them on the root window, whatever grabs there are. A game that reads the mouse as raw input (Wine does,
// for any game that registers for it; SDL does in its relative mode) goes on turning its camera
// So while the overlay has the mouse, the raw events are taken out of what the game asked for, and put
// back when it is given back: the shim notes every XISelectEvents() that asks for them

namespace {

struct XiMask { int deviceid; int mask_len; unsigned char* mask; };   // XIEventMask of libXi

struct XiRec {
    bool used;
    void* dpy;
    unsigned long win;
    int n;
    int deviceid[4];
    int len[4];
    unsigned char bytes[4][16];
};

static XiRec g_xi[16];
static pthread_mutex_t g_xi_lock = PTHREAD_MUTEX_INITIALIZER;
// Serialize selection changes with window destruction so restoring a saved XI
// mask can never target a window that has already been destroyed
static pthread_mutex_t g_xi_request_lock = PTHREAD_MUTEX_INITIALIZER;
static std::atomic<int> g_x11_raw_block{0};
static std::atomic<bool> g_xi_local_block{false};
static pthread_mutex_t g_xi_control_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_xi_control_fd = -1;
static pthread_once_t g_xi_path_once = PTHREAD_ONCE_INIT;
static pthread_once_t g_xi_watch_once = PTHREAD_ONCE_INIT;
static char g_xi_lock_path[PATH_MAX];

// Wine may receive XInput in several processes. A shared, per-prefix lock announces that one
// overlay holds input. The kernel drops the lock if its owner exits, including after a crash
static void xi_shared_init()
{
    const char* prefix = std::getenv("WINEPREFIX");
    const char* runtime = std::getenv("XDG_RUNTIME_DIR");
    const char* display = std::getenv("DISPLAY");
    if (!prefix || !*prefix || !runtime || !*runtime || !display || !*display) return;
    uint64_t hash = UINT64_C(14695981039346656037);
    const char* parts[] = {prefix, display};
    for (const char* s : parts) {
        for (; *s; ++s) { hash ^= (unsigned char)*s; hash *= UINT64_C(1099511628211); }
        hash ^= 0xff; hash *= UINT64_C(1099511628211);
    }
    const int n = std::snprintf(g_xi_lock_path, sizeof(g_xi_lock_path),
                                "%s/at-overlay-xinput-%016llx.lock", runtime,
                                (unsigned long long)hash);
    if (n < 0 || (size_t)n >= sizeof(g_xi_lock_path)) g_xi_lock_path[0] = 0;
}

static int xi_shared_open()
{
    pthread_once(&g_xi_path_once, xi_shared_init);
    if (!g_xi_lock_path[0]) return -1;
    int fd = open(g_xi_lock_path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    struct stat st;
    if (fd >= 0 && (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != getuid())) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool xi_shared_is_blocked(int fd)
{
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
        flock(fd, LOCK_UN);
        return false;
    }
    return errno == EWOULDBLOCK || errno == EAGAIN;
}

// XInput2 core input: key 2-3, button 4-5, motion 6; raw key/button/motion 13-17
// Touch input (18-24) is left alone here; the overlay only takes mouse/keyboard input
static bool xi_is_game_input(int type)
{
    return (type >= 2 && type <= 6) || (type >= 13 && type <= 17);
}

static bool xi_has_game_input(const unsigned char* m, int len)
{
    for (int t = 2; t <= 17; ++t) {
        if (xi_is_game_input(t) && (t / 8) < len && (m[t / 8] & (1u << (t % 8))))
            return true;
    }
    return false;
}

static void xi_clear_game_input(unsigned char* m, int len)
{
    for (int t = 2; t <= 17; ++t) {
        if (xi_is_game_input(t) && (t / 8) < len)
            m[t / 8] &= (unsigned char)~(1u << (t % 8));
    }
}

typedef int (*xi_select_fn)(void*, unsigned long, XiMask*, int);
typedef int (*x_flush_fn)(void*);
typedef int (*x_close_fn)(void*);

// libX11 / libXi functions: asked of the next library in line, or by name from the one in the process
static void* x_real(const char* name, const char* lib)
{
    void* p = real_dlsym(RTLD_NEXT, name);
    if (!p) {
        void* h = dlopen(lib, RTLD_LAZY | RTLD_NOLOAD);
        if (h) {
            p = real_dlsym(h, name);
            dlclose(h);
        }
    }
    return p;
}

// While editing, remember game grab requests and report success without forwarding them to X11
// Release existing game grabs on entry and restore them when the overlay gives back the pointer
// The overlay grabs the pointer without confinement on its own XCB connection
struct GamePointerGrab {
    Display* display;
    bool core_requested, core_active;
    Window core_window;
    Bool core_owner_events;
    unsigned int core_event_mask;
    int core_pointer_mode, core_keyboard_mode;
    Window core_confine_to;
    Cursor core_cursor;
    bool xi_requested, xi_active;
    int xi_device;
    Window xi_window;
    Time xi_time;
    Cursor xi_cursor;
    int xi_grab_mode, xi_paired_mode;
    Bool xi_owner_events;
    int xi_mask_len;
    unsigned char xi_mask[64];
};

static GamePointerGrab g_game_pointer_grabs[8]{};
static pthread_mutex_t g_game_pointer_grabs_lock = PTHREAD_MUTEX_INITIALIZER;

static GamePointerGrab* game_pointer_grab(Display* display, bool create)
{
    GamePointerGrab* free_slot = nullptr;
    for (GamePointerGrab& grab : g_game_pointer_grabs) {
        if (grab.display == display) return &grab;
        if (!grab.display && !free_slot) free_slot = &grab;
    }
    if (create && free_slot) {
        memset(free_slot, 0, sizeof(*free_slot));
        free_slot->display = display;
        return free_slot;
    }
    return nullptr;
}

static void game_pointer_grabs_set_block(bool blocked)
{
    using UngrabPointerFn = int (*)(Display*, Time);
    using UngrabDeviceFn = int (*)(Display*, int, Time);
    using GrabPointerFn = int (*)(Display*, Window, Bool, unsigned int, int, int,
                                  Window, Cursor, Time);
    using GrabDeviceFn = int (*)(Display*, int, Window, Time, Cursor, int, int, Bool, XiMask*);
    auto ungrab_pointer = reinterpret_cast<UngrabPointerFn>(x_real("XUngrabPointer", "libX11.so.6"));
    auto ungrab_device = reinterpret_cast<UngrabDeviceFn>(x_real("XIUngrabDevice", "libXi.so.6"));
    auto grab_pointer = reinterpret_cast<GrabPointerFn>(x_real("XGrabPointer", "libX11.so.6"));
    auto grab_device = reinterpret_cast<GrabDeviceFn>(x_real("XIGrabDevice", "libXi.so.6"));

    pthread_mutex_lock(&g_game_pointer_grabs_lock);
    for (GamePointerGrab& grab : g_game_pointer_grabs) {
        if (!grab.display) continue;
        if (blocked) {
            if (grab.core_active && ungrab_pointer) {
                ungrab_pointer(grab.display, CurrentTime);
                grab.core_active = false;
                LOG("x11: released the game's core pointer grab for overlay editing");
            }
            if (grab.xi_active && ungrab_device) {
                ungrab_device(grab.display, grab.xi_device, CurrentTime);
                grab.xi_active = false;
                LOG("x11: released the game's XI2 pointer grab for overlay editing");
            }
        } else {
            if (grab.core_requested && grab_pointer) {
                const int status = grab_pointer(grab.display, grab.core_window, grab.core_owner_events,
                    grab.core_event_mask, grab.core_pointer_mode, grab.core_keyboard_mode,
                    grab.core_confine_to, grab.core_cursor, CurrentTime);
                grab.core_active = status == GrabSuccess;
                LOG("x11: restored the game's core pointer grab -> %d", status);
            }
            if (grab.xi_requested && grab_device && grab.xi_mask_len > 0) {
                XiMask mask{grab.xi_device, grab.xi_mask_len, grab.xi_mask};
                const int status = grab_device(grab.display, grab.xi_device, grab.xi_window,
                    grab.xi_time, grab.xi_cursor, grab.xi_grab_mode, grab.xi_paired_mode,
                    grab.xi_owner_events, &mask);
                grab.xi_active = status == GrabSuccess;
                LOG("x11: restored the game's XI2 pointer grab -> %d", status);
            }
        }
    }
    pthread_mutex_unlock(&g_game_pointer_grabs_lock);
}

static xi_select_fn xi_select_real()
{
    static std::atomic<void*> s{nullptr};
    void* p = s.load(std::memory_order_acquire);
    if (!p) {
        p = x_real("XISelectEvents", "libXi.so.6");
        if (p) s.store(p, std::memory_order_release);
    }
    return (xi_select_fn)p;
}

// Apply the recorded selection, removing game input while the overlay owns it
static void xi_apply(const XiRec& r, bool without_game_input)
{
    xi_select_fn sel = xi_select_real();
    static std::atomic<void*> s_flush{nullptr};
    x_flush_fn flush = (x_flush_fn)s_flush.load(std::memory_order_acquire);
    if (!flush) {
        flush = (x_flush_fn)x_real("XFlush", "libX11.so.6");
        if (flush) s_flush.store((void*)flush, std::memory_order_release);
    }
    if (!sel) return;

    XiMask masks[4];
    unsigned char bytes[4][16];
    for (int i = 0; i < r.n; ++i) {
        memcpy(bytes[i], r.bytes[i], sizeof(bytes[i]));
        if (without_game_input) xi_clear_game_input(bytes[i], r.len[i]);
        masks[i].deviceid = r.deviceid[i];
        masks[i].mask_len = r.len[i];
        masks[i].mask = bytes[i];
    }
    sel(r.dpy, r.win, masks, r.n);
    if (flush) flush(r.dpy);
}

static void xi_set_block(bool on)
{
    XiRec snapshot[16];
    pthread_mutex_lock(&g_xi_request_lock);
    pthread_mutex_lock(&g_xi_lock);
    if (g_x11_raw_block.exchange(on ? 1 : 0) != (on ? 1 : 0)) {
        memcpy(snapshot, g_xi, sizeof(snapshot));
        LOG("x11: raw input %s in pid %d", on ? "blocked" : "restored", (int)getpid());
    } else {
        pthread_mutex_unlock(&g_xi_lock);
        pthread_mutex_unlock(&g_xi_request_lock);
        return;
    }
    pthread_mutex_unlock(&g_xi_lock);
    game_pointer_grabs_set_block(on);
    for (const XiRec& r : snapshot) {
        if (r.used)
            xi_apply(r, on);
    }
    pthread_mutex_unlock(&g_xi_request_lock);
}

static void* xi_watch_shared(void*)
{
    const int fd = xi_shared_open();
    if (fd < 0) return nullptr;
    for (;;) {
        xi_set_block(g_xi_local_block.load() || xi_shared_is_blocked(fd));
        const struct timespec delay = {0, 20 * 1000 * 1000};
        nanosleep(&delay, nullptr);
    }
    return nullptr;
}

static void xi_start_watcher()
{
    pthread_once(&g_xi_path_once, xi_shared_init);
    if (!g_xi_lock_path[0]) return;
    pthread_t thread;
    if (pthread_create(&thread, nullptr, xi_watch_shared, nullptr) == 0)
        pthread_detach(thread);
    else
        LOG("x11: cannot start cross-process input watcher");
}

} // namespace

// The overlay holds the mouse (1) or gives it back (0)
EXPORT void at_overlay_x11_raw_block(int on)
{
    if (g_x11_raw_off.load()) {
        LOG("x11: raw mouse input is left alone (AT_OVERLAY_NO_X11_RAW)");
        return;
    }
    g_xi_local_block.store(on != 0);
    pthread_mutex_lock(&g_xi_control_lock);
    if (on && g_xi_control_fd < 0) {
        const int fd = xi_shared_open();
        if (fd >= 0) {
            int result;
            do { result = flock(fd, LOCK_SH); } while (result < 0 && errno == EINTR);
            if (result == 0) g_xi_control_fd = fd;
            else close(fd);
        }
    } else if (!on && g_xi_control_fd >= 0) {
        close(g_xi_control_fd);
        g_xi_control_fd = -1;
    }
    pthread_mutex_unlock(&g_xi_control_lock);
    bool shared = false;
    if (!on) {
        const int fd = xi_shared_open();
        if (fd >= 0) {
            shared = xi_shared_is_blocked(fd);
            close(fd);
        }
    }
    xi_set_block(on != 0 || shared);
}

EXPORT int XISelectEvents(void* dpy, unsigned long win, XiMask* masks, int num_masks)
{
    xi_select_fn real = xi_select_real();
    if (!real) return 1;   // BadRequest-ish: nothing to forward to
    pthread_mutex_lock(&g_xi_request_lock);
    if (g_x11_raw_off.load()) {
        const int result = real(dpy, win, masks, num_masks);
        pthread_mutex_unlock(&g_xi_request_lock);
        return result;
    }

    // Record both ordinary and raw input selections so either XInput2 path can be stopped
    bool any_input = false;
    for (int i = 0; masks && i < num_masks; ++i) {
        if (masks[i].mask && xi_has_game_input(masks[i].mask, masks[i].mask_len))
            any_input = true;
    }

    pthread_mutex_lock(&g_xi_lock);
    int slot = -1, free_slot = -1;
    for (int i = 0; i < 16; ++i) {
        if (g_xi[i].used && g_xi[i].dpy == dpy && g_xi[i].win == win) slot = i;
        if (!g_xi[i].used && free_slot < 0) free_slot = i;
    }
    if (any_input && num_masks <= 4 && (slot >= 0 || free_slot >= 0)) {
        XiRec& r = g_xi[slot >= 0 ? slot : free_slot];
        memset(&r, 0, sizeof(r));
        r.used = true; r.dpy = dpy; r.win = win; r.n = num_masks;
        bool fits = true;
        for (int i = 0; i < num_masks; ++i) {
            if (masks[i].mask_len > 16) fits = false;
            else {
                r.deviceid[i] = masks[i].deviceid;
                r.len[i] = masks[i].mask_len;
                if (masks[i].mask) memcpy(r.bytes[i], masks[i].mask, (size_t)masks[i].mask_len);
            }
        }
        if (!fits) r.used = false;
    } else if (!any_input && slot >= 0) {
        g_xi[slot].used = false;                 // the game no longer asks for input there
    }
    if (any_input)
        LOG("x11: XISelectEvents(display %p, window 0x%lx) input selection recorded (blocked now: %d)",
            dpy, win, g_x11_raw_block.load());

    if (any_input)
        pthread_once(&g_xi_watch_once, xi_start_watcher);

    if (any_input && g_x11_raw_block.load() && num_masks <= 4) {
        // The overlay has input: remove key/button/motion events from the game selection
        XiMask copy[4];
        unsigned char bytes[4][16];
        for (int i = 0; i < num_masks; ++i) {
            copy[i] = masks[i];
            if (masks[i].mask && masks[i].mask_len <= 16) {
                memcpy(bytes[i], masks[i].mask, (size_t)masks[i].mask_len);
                xi_clear_game_input(bytes[i], masks[i].mask_len);
                copy[i].mask = bytes[i];
            }
        }
        const int result = real(dpy, win, copy, num_masks);
        pthread_mutex_unlock(&g_xi_lock);
        pthread_mutex_unlock(&g_xi_request_lock);
        return result;
    }
    const int result = real(dpy, win, masks, num_masks);
    pthread_mutex_unlock(&g_xi_lock);
    pthread_mutex_unlock(&g_xi_request_lock);
    return result;
}

// Trace the game's own pointer grabs while diagnosing overlay interaction. The overlay's grab is
// made on its private XCB connection, so calls arriving here belong to the game or another library
// inside it. Forward every request unchanged; these hooks only report who already owns the device
EXPORT int XGrabPointer(Display* display, Window grab_window, Bool owner_events,
                        unsigned int event_mask, int pointer_mode, int keyboard_mode,
                        Window confine_to, Cursor cursor, Time time)
{
    using Fn = int (*)(Display*, Window, Bool, unsigned int, int, int, Window, Cursor, Time);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load(std::memory_order_acquire));
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("XGrabPointer", "libX11.so.6"));
        if (!real) return GrabNotViewable;
        cache.store(reinterpret_cast<void*>(real), std::memory_order_release);
    }
    if (g_x11_raw_block.load(std::memory_order_relaxed)) {
        pthread_mutex_lock(&g_game_pointer_grabs_lock);
        GamePointerGrab* grab = game_pointer_grab(display, true);
        if (grab) {
            grab->core_requested = true;
            grab->core_active = false;
            grab->core_window = grab_window;
            grab->core_owner_events = owner_events;
            grab->core_event_mask = event_mask;
            grab->core_pointer_mode = pointer_mode;
            grab->core_keyboard_mode = keyboard_mode;
            grab->core_confine_to = confine_to;
            grab->core_cursor = cursor;
            grab->xi_requested = false;
            grab->xi_active = false;
        }
        pthread_mutex_unlock(&g_game_pointer_grabs_lock);
        LOG("x11: suppressed the game's pointer grab during overlay editing");
        return GrabSuccess;
    }
    const int status = real(display, grab_window, owner_events, event_mask, pointer_mode,
                            keyboard_mode, confine_to, cursor, time);
    if (status == GrabSuccess) {
        pthread_mutex_lock(&g_game_pointer_grabs_lock);
        GamePointerGrab* grab = game_pointer_grab(display, true);
        if (grab) {
            grab->core_requested = true;
            grab->core_active = true;
            grab->core_window = grab_window;
            grab->core_owner_events = owner_events;
            grab->core_event_mask = event_mask;
            grab->core_pointer_mode = pointer_mode;
            grab->core_keyboard_mode = keyboard_mode;
            grab->core_confine_to = confine_to;
            grab->core_cursor = cursor;
            grab->xi_requested = false;
            grab->xi_active = false;
        }
        pthread_mutex_unlock(&g_game_pointer_grabs_lock);
    }
    LOG("x11: game XGrabPointer(window 0x%lx, mask 0x%x) -> %d", grab_window, event_mask, status);
    return status;
}

EXPORT int XUngrabPointer(Display* display, Time time)
{
    using Fn = int (*)(Display*, Time);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load(std::memory_order_acquire));
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("XUngrabPointer", "libX11.so.6"));
        if (!real) return 0;
        cache.store(reinterpret_cast<void*>(real), std::memory_order_release);
    }
    pthread_mutex_lock(&g_game_pointer_grabs_lock);
    if (GamePointerGrab* grab = game_pointer_grab(display, false)) {
        grab->core_requested = false;
        grab->core_active = false;
    }
    pthread_mutex_unlock(&g_game_pointer_grabs_lock);
    if (g_x11_raw_block.load(std::memory_order_relaxed)) {
        LOG("x11: suppressed the game's pointer ungrab during overlay editing");
        return 1;
    }
    const int result = real(display, time);
    LOG("x11: game XUngrabPointer");
    return result;
}

EXPORT int XIGrabDevice(Display* display, int deviceid, Window grab_window, Time time,
                        Cursor cursor, int grab_mode, int paired_device_mode,
                        Bool owner_events, XiMask* mask)
{
    using Fn = int (*)(Display*, int, Window, Time, Cursor, int, int, Bool, XiMask*);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load(std::memory_order_acquire));
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("XIGrabDevice", "libXi.so.6"));
        if (!real) return GrabNotViewable;
        cache.store(reinterpret_cast<void*>(real), std::memory_order_release);
    }
    if (g_x11_raw_block.load(std::memory_order_relaxed) && mask && mask->mask && mask->mask_len > 0 &&
        mask->mask_len <= (int)sizeof(g_game_pointer_grabs[0].xi_mask)) {
        pthread_mutex_lock(&g_game_pointer_grabs_lock);
        GamePointerGrab* grab = game_pointer_grab(display, true);
        if (grab) {
            grab->xi_requested = true;
            grab->xi_active = false;
            grab->xi_device = deviceid;
            grab->xi_window = grab_window;
            grab->xi_time = time;
            grab->xi_cursor = cursor;
            grab->xi_grab_mode = grab_mode;
            grab->xi_paired_mode = paired_device_mode;
            grab->xi_owner_events = owner_events;
            grab->xi_mask_len = mask->mask_len;
            memcpy(grab->xi_mask, mask->mask, (size_t)mask->mask_len);
            grab->core_requested = false;
            grab->core_active = false;
        }
        pthread_mutex_unlock(&g_game_pointer_grabs_lock);
        LOG("x11: suppressed the game's XI2 pointer grab during overlay editing");
        return GrabSuccess;
    }
    const int status = real(display, deviceid, grab_window, time, cursor, grab_mode,
                            paired_device_mode, owner_events, mask);
    if (status == GrabSuccess) {
        pthread_mutex_lock(&g_game_pointer_grabs_lock);
        GamePointerGrab* grab = game_pointer_grab(display, true);
        if (grab && mask && mask->mask && mask->mask_len > 0 &&
            mask->mask_len <= (int)sizeof(grab->xi_mask)) {
            grab->xi_requested = true;
            grab->xi_active = true;
            grab->xi_device = deviceid;
            grab->xi_window = grab_window;
            grab->xi_time = time;
            grab->xi_cursor = cursor;
            grab->xi_grab_mode = grab_mode;
            grab->xi_paired_mode = paired_device_mode;
            grab->xi_owner_events = owner_events;
            grab->xi_mask_len = mask->mask_len;
            memcpy(grab->xi_mask, mask->mask, (size_t)mask->mask_len);
            grab->core_requested = false;
            grab->core_active = false;
        }
        pthread_mutex_unlock(&g_game_pointer_grabs_lock);
    }
    LOG("x11: game XIGrabDevice(device %d, window 0x%lx) -> %d", deviceid, grab_window, status);
    return status;
}

EXPORT int XIUngrabDevice(Display* display, int deviceid, Time time)
{
    using Fn = int (*)(Display*, int, Time);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load(std::memory_order_acquire));
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("XIUngrabDevice", "libXi.so.6"));
        if (!real) return 0;
        cache.store(reinterpret_cast<void*>(real), std::memory_order_release);
    }
    pthread_mutex_lock(&g_game_pointer_grabs_lock);
    if (GamePointerGrab* grab = game_pointer_grab(display, false)) {
        if (grab->xi_device == deviceid) {
            grab->xi_requested = false;
            grab->xi_active = false;
        }
    }
    pthread_mutex_unlock(&g_game_pointer_grabs_lock);
    if (g_x11_raw_block.load(std::memory_order_relaxed)) {
        LOG("x11: suppressed the game's XI2 pointer ungrab during overlay editing");
        return 0;
    }
    const int result = real(display, deviceid, time);
    LOG("x11: game XIUngrabDevice(device %d)", deviceid);
    return result;
}

// Filter game keyboard events without taking shortcuts away from the window manager
static pthread_mutex_t g_x11_key_state_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_x11_game_keys[256]{};

static bool x11_discard_key_event(int type, unsigned int keycode)
{
    if (keycode >= 256) return type == KeyPress && g_x11_raw_block.load();

    pthread_mutex_lock(&g_x11_key_state_lock);
    const bool blocked = g_x11_raw_block.load(std::memory_order_relaxed);
    bool discard = false;
    if (type == KeyPress) {
        discard = blocked;
        if (!blocked) g_x11_game_keys[keycode] = true;
    } else {
        const bool game_received_press = g_x11_game_keys[keycode];
        g_x11_game_keys[keycode] = false;
        discard = blocked && !game_received_press;
    }
    pthread_mutex_unlock(&g_x11_key_state_lock);
    return discard;
}

static bool x11_discard_input(const XEvent* event)
{
    if (!event) return false;
    if (event->type == KeyPress || event->type == KeyRelease)
        return x11_discard_key_event(event->type, event->xkey.keycode);
    if (!g_x11_raw_block.load())
        return false;
    switch (event->type) {
    case ButtonPress:
    case MotionNotify:
        return true;
    case ButtonRelease:
        return false;
    case GenericEvent:
        // XI2 delivers raw and window mouse/key events through XGenericEventCookie
        // XNextEvent returns the cookie before XGetEventData decodes its payload,
        // but evtype is already available here and lets us discard it safely
        switch (event->xcookie.evtype) {
        case 2:  // XI_KeyPress
        case 4:  // XI_ButtonPress
        case 6:  // XI_Motion
        case 13: // XI_RawKeyPress
        case 15: // XI_RawButtonPress
        case 17: // XI_RawMotion
            return true;
        case 3:  // XI_KeyRelease
        case 5:  // XI_ButtonRelease
        case 14: // XI_RawKeyRelease
        case 16: // XI_RawButtonRelease
            return false;
        default:
            return false;
        }
    default:
        return false;
    }
}

struct AtXPredicate {
    Bool (*predicate)(Display*, XEvent*, XPointer);
    XPointer arg;
};

static Bool at_x_predicate(Display* display, XEvent* event, XPointer arg)
{
    AtXPredicate* context = reinterpret_cast<AtXPredicate*>(arg);
    const bool discard = x11_discard_input(event);
    return discard || context->predicate(display, event, context->arg);
}

// SDL drains XPending() using XNextEvent(). Do not wait for another event
// after discarding one: SDL expects XNextEvent to return immediately
EXPORT int XPending(Display* display)
{
    using Fn = int (*)(Display*);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load(std::memory_order_acquire));
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("XPending", "libX11.so.6"));
        if (!real) return 0;
        cache.store(reinterpret_cast<void*>(real), std::memory_order_release);
    }
    const int count = real(display);
    return count;
}

EXPORT int XNextEvent(Display* display, XEvent* event)
{
    using Fn = int (*)(Display*, XEvent*);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load());
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("XNextEvent", "libX11.so.6"));
        if (!real) return 0;
        cache.store(reinterpret_cast<void*>(real));
    }
    const int result = real(display, event);
    const bool discard = x11_discard_input(event);
    if (discard) {
        event->type = NoExpose;
    }
    return result;
}

// The overlay polls with XCB. Restrict this Xlib bitmap only inside the game
EXPORT int XQueryKeymap(Display* display, char keys[32])
{
    using Fn = int (*)(Display*, char*);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load());
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("XQueryKeymap", "libX11.so.6"));
        if (!real) return 0;
        cache.store(reinterpret_cast<void*>(real));
    }
    const int result = real(display, keys);
    if (g_x11_raw_block.load()) {
        std::memset(keys, 0, 32);
    }
    return result;
}

// Unity and other native X11 games often poll mouse buttons instead of consuming
// ButtonPress/Release events. Hide the held state while the overlay owns input
struct AtXPointerSnapshot {
    Display* display;
    Window window;
    Window root, child;
    double root_x, root_y, win_x, win_y;
    bool used;
};

static AtXPointerSnapshot g_x_pointer_positions[16]{};
static pthread_mutex_t g_x_pointer_lock = PTHREAD_MUTEX_INITIALIZER;

static AtXPointerSnapshot x_pointer_position(Display* display, Window window,
                                             const AtXPointerSnapshot& current, bool freeze)
{
    pthread_mutex_lock(&g_x_pointer_lock);
    int slot = -1, free_slot = -1;
    for (int i = 0; i < 16; ++i) {
        if (g_x_pointer_positions[i].used && g_x_pointer_positions[i].display == display &&
            g_x_pointer_positions[i].window == window) {
            slot = i;
            break;
        }
        if (!g_x_pointer_positions[i].used && free_slot < 0) free_slot = i;
    }
    if (freeze && slot >= 0) {
        const AtXPointerSnapshot saved = g_x_pointer_positions[slot];
        pthread_mutex_unlock(&g_x_pointer_lock);
        return saved;
    }
    if (slot < 0) slot = free_slot >= 0 ? free_slot : 0;
    g_x_pointer_positions[slot] = current;
    g_x_pointer_positions[slot].used = true;
    pthread_mutex_unlock(&g_x_pointer_lock);
    return current;
}

static void x_pointer_forget(Display* display, Window window, bool all_windows)
{
    pthread_mutex_lock(&g_x_pointer_lock);
    for (AtXPointerSnapshot& position : g_x_pointer_positions) {
        if (position.used && position.display == display &&
            (all_windows || position.window == window))
            position.used = false;
    }
    pthread_mutex_unlock(&g_x_pointer_lock);
}

EXPORT Bool XQueryPointer(Display* display, Window window, Window* root_return,
                          Window* child_return, int* root_x, int* root_y,
                          int* win_x, int* win_y, unsigned int* mask_return)
{
    using Fn = Bool (*)(Display*, Window, Window*, Window*, int*, int*, int*, int*, unsigned int*);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load(std::memory_order_acquire));
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("XQueryPointer", "libX11.so.6"));
        if (!real) return False;
        cache.store(reinterpret_cast<void*>(real), std::memory_order_release);
    }
    Window root = None, child = None;
    int rx = 0, ry = 0, wx = 0, wy = 0;
    unsigned int mask = 0;
    const Bool result = real(display, window, &root, &child, &rx, &ry, &wx, &wy, &mask);
    if (result) {
        const AtXPointerSnapshot current{display, window, root, child, (double)rx, (double)ry,
                                         (double)wx, (double)wy, true};
        const bool blocked = g_x11_raw_block.load(std::memory_order_relaxed);
        const AtXPointerSnapshot position = x_pointer_position(display, window, current, blocked);
        if (root_return) *root_return = position.root;
        if (child_return) *child_return = position.child;
        if (root_x) *root_x = (int)position.root_x;
        if (root_y) *root_y = (int)position.root_y;
        if (win_x) *win_x = (int)position.win_x;
        if (win_y) *win_y = (int)position.win_y;
        if (mask_return) *mask_return = mask;
    }
    if (result && mask_return && g_x11_raw_block.load(std::memory_order_relaxed)) {
        *mask_return &= ~(Button1Mask | Button2Mask | Button3Mask | Button4Mask | Button5Mask);
    }
    return result;
}

// Unity's XInput2 backend can poll button state directly and bypass XQueryPointer
// and the event queue. Hide the same held-button bits from that path as well
struct AtXIButtonState { int mask_len; unsigned char* mask; };
struct AtXIModifierState { int base, latched, locked, effective; };

EXPORT Bool XIQueryPointer(Display* display, int deviceid, Window window,
                           Window* root_return, Window* child_return,
                           double* root_x, double* root_y, double* win_x, double* win_y,
                           AtXIButtonState* buttons, AtXIModifierState* mods, AtXIModifierState* group)
{
    using Fn = Bool (*)(Display*, int, Window, Window*, Window*, double*, double*, double*, double*,
                        AtXIButtonState*, AtXIModifierState*, AtXIModifierState*);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load(std::memory_order_acquire));
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("XIQueryPointer", "libXi.so.6"));
        if (!real) return False;
        cache.store(reinterpret_cast<void*>(real), std::memory_order_release);
    }
    Window root = None, child = None;
    double rx = 0.0, ry = 0.0, wx = 0.0, wy = 0.0;
    const Bool result = real(display, deviceid, window, &root, &child,
                             &rx, &ry, &wx, &wy, buttons, mods, group);
    if (result) {
        const AtXPointerSnapshot current{display, window, root, child, rx, ry, wx, wy, true};
        const bool blocked = g_x11_raw_block.load(std::memory_order_relaxed);
        const AtXPointerSnapshot position = x_pointer_position(display, window, current, blocked);
        if (root_return) *root_return = position.root;
        if (child_return) *child_return = position.child;
        if (root_x) *root_x = position.root_x;
        if (root_y) *root_y = position.root_y;
        if (win_x) *win_x = position.win_x;
        if (win_y) *win_y = position.win_y;
    }
    if (result && buttons && buttons->mask && g_x11_raw_block.load(std::memory_order_relaxed)) {
        for (unsigned button = 1; button <= 5; ++button) {
            // XI2 button masks use the button number as the bit index
            const unsigned bit = button;
            if ((int)(bit / 8) < buttons->mask_len)
                buttons->mask[bit / 8] &= (unsigned char)~(1u << (bit % 8));
        }
    }
    return result;
}

EXPORT Bool XCheckIfEvent(Display* display, XEvent* event,
                          Bool (*predicate)(Display*, XEvent*, XPointer), XPointer arg)
{
    using Fn = Bool (*)(Display*, XEvent*, Bool (*)(Display*, XEvent*, XPointer), XPointer);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load());
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("XCheckIfEvent", "libX11.so.6"));
        if (!real) return False;
        cache.store(reinterpret_cast<void*>(real));
    }
    AtXPredicate context{predicate, arg};
    while (real(display, event, at_x_predicate, reinterpret_cast<XPointer>(&context)))
        if (!x11_discard_input(event)) return True;
    return False;
}

EXPORT Bool XCheckTypedWindowEvent(Display* display, Window window, int type, XEvent* event)
{
    using Fn = Bool (*)(Display*, Window, int, XEvent*);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load());
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("XCheckTypedWindowEvent", "libX11.so.6"));
        if (!real) return False;
        cache.store(reinterpret_cast<void*>(real));
    }
    while (real(display, window, type, event)) {
        const bool discard = x11_discard_input(event);
        if (!discard) return True;
    }
    return False;
}

EXPORT int XWindowEvent(Display* display, Window window, long mask, XEvent* event)
{
    using Fn = int (*)(Display*, Window, long, XEvent*);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load());
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("XWindowEvent", "libX11.so.6"));
        if (!real) return 0;
        cache.store(reinterpret_cast<void*>(real));
    }
    int result;
    do {
        result = real(display, window, mask, event);
        const bool discard = x11_discard_input(event);
        if (!discard) break;
    } while (true);
    return result;
}

// SDL games can obtain mouse buttons from SDL's own event queue or cached state,
// bypassing the Xlib queue. These hooks are dormant unless the overlay has input
static void* sdl_real(const char* name)
{
    return x_real(name, "libSDL2-2.0.so.0");
}

static bool sdl_mouse_event(const void* event)
{
    if (!event) return false;
    uint32_t type;
    std::memcpy(&type, event, sizeof(type));
    // SDL_MOUSEMOTION, SDL_MOUSEBUTTONDOWN/UP and SDL_MOUSEWHEEL (SDL2 ABI)
    return type >= 0x400 && type <= 0x403;
}

static bool sdl_keyboard_event(const void* event)
{
    if (!event) return false;
    uint32_t type;
    std::memcpy(&type, event, sizeof(type));
    return type == 0x300 || type == 0x301; // SDL_KEYDOWN / SDL_KEYUP
}

static bool sdl_discard_input(const void* event)
{
    if (!event) return false;

    uint32_t type = 0;
    std::memcpy(&type, event, sizeof(type));
    if (sdl_keyboard_event(event)) {
        int scancode = -1;
        std::memcpy(&scancode, static_cast<const unsigned char*>(event) + 16, sizeof(scancode));
        static pthread_mutex_t key_state_lock = PTHREAD_MUTEX_INITIALIZER;
        static bool game_keys[512]{};
        pthread_mutex_lock(&key_state_lock);
        const bool blocked = g_x11_raw_block.load(std::memory_order_relaxed);
        bool discard = false;
        if (type == 0x300) {
            discard = blocked;
            if (!blocked && scancode >= 0 && scancode < 512)
                game_keys[scancode] = true;
        } else {
            const bool game_received_press = scancode >= 0 && scancode < 512 && game_keys[scancode];
            if (scancode >= 0 && scancode < 512)
                game_keys[scancode] = false;
            discard = blocked && !game_received_press;
        }
        pthread_mutex_unlock(&key_state_lock);
        return discard;
    }
    if (!g_x11_raw_block.load(std::memory_order_relaxed)) return false;
    if (sdl_mouse_event(event))
        return type != 0x402; // let SDL_MOUSEBUTTONUP clear held mouse buttons
    return false;
}

EXPORT int SDL_PollEvent(void* event)
{
    using Fn = int (*)(void*);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load());
    if (!real) {
        real = reinterpret_cast<Fn>(sdl_real("SDL_PollEvent"));
        if (!real) return 0;
        cache.store(reinterpret_cast<void*>(real));
    }
    if (!event) return real(event);
    int result;
    do {
        result = real(event);
        if (result > 0 && sdl_discard_input(event)) {
            continue;
        }
        break;
    } while (result > 0);
    return result;
}

EXPORT int SDL_WaitEvent(void* event)
{
    using Fn = int (*)(void*);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load(std::memory_order_acquire));
    if (!real) {
        real = reinterpret_cast<Fn>(sdl_real("SDL_WaitEvent"));
        if (!real) return 0;
        cache.store(reinterpret_cast<void*>(real), std::memory_order_release);
    }
    if (!event) return real(event);
    for (;;) {
        const int result = real(event);
        if (result <= 0 || !sdl_discard_input(event)) return result;
    }
}

EXPORT int SDL_WaitEventTimeout(void* event, int timeout)
{
    using Fn = int (*)(void*, int);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load(std::memory_order_acquire));
    if (!real) {
        real = reinterpret_cast<Fn>(sdl_real("SDL_WaitEventTimeout"));
        if (!real) return 0;
        cache.store(reinterpret_cast<void*>(real), std::memory_order_release);
    }
    if (!event) return real(event, timeout);
    const auto start = std::chrono::steady_clock::now();
    int remaining = timeout;
    for (;;) {
        const int result = real(event, remaining);
        if (result <= 0 || !sdl_discard_input(event)) return result;
        if (timeout >= 0) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start).count();
            remaining = elapsed >= timeout ? 0 : timeout - static_cast<int>(elapsed);
            if (remaining == 0) return 0;
        }
    }
}

// SDL_PeepEvents action values: ADDEVENT=0, PEEKEVENT=1, GETEVENT=2
EXPORT int SDL_PeepEvents(void* events, int count, int action, uint32_t min_type, uint32_t max_type)
{
    using Fn = int (*)(void*, int, int, uint32_t, uint32_t);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load(std::memory_order_acquire));
    if (!real) {
        real = reinterpret_cast<Fn>(sdl_real("SDL_PeepEvents"));
        if (!real) return -1;
        cache.store(reinterpret_cast<void*>(real), std::memory_order_release);
    }
    const int result = real(events, count, action, min_type, max_type);
    if (result <= 0 || !events || action == 0) return result;

    // SDL_Event is a 56-byte, 8-byte-aligned union in both SDL2 ABIs
    constexpr size_t kSdlEventSize = 56;
    auto* bytes = static_cast<unsigned char*>(events);
    int kept = 0;
    for (int i = 0; i < result; ++i) {
        void* current = bytes + static_cast<size_t>(i) * kSdlEventSize;
        if (sdl_discard_input(current)) {
            continue;
        }
        if (kept != i)
            std::memmove(bytes + static_cast<size_t>(kept) * kSdlEventSize, current, kSdlEventSize);
        ++kept;
    }
    return kept;
}

struct SdlMousePosition {
    std::atomic<int> x{0}, y{0};
    std::atomic<bool> has_x{false}, has_y{false};
};

static void sdl_freeze_position(SdlMousePosition& position, bool blocked, int* x, int* y)
{
    if (x) {
        if (blocked && position.has_x.load()) *x = position.x.load();
        else { position.x.store(*x); position.has_x.store(true); }
    }
    if (y) {
        if (blocked && position.has_y.load()) *y = position.y.load();
        else { position.y.store(*y); position.has_y.store(true); }
    }
}

EXPORT uint32_t SDL_GetMouseState(int* x, int* y)
{
    using Fn = uint32_t (*)(int*, int*);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load());
    if (!real) {
        real = reinterpret_cast<Fn>(sdl_real("SDL_GetMouseState"));
        if (!real) return 0;
        cache.store(reinterpret_cast<void*>(real));
    }
    const uint32_t buttons = real(x, y);
    const bool blocked = g_x11_raw_block.load();
    static SdlMousePosition position;
    sdl_freeze_position(position, blocked, x, y);
    return blocked ? 0 : buttons;
}

EXPORT uint32_t SDL_GetRelativeMouseState(int* x, int* y)
{
    using Fn = uint32_t (*)(int*, int*);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load());
    if (!real) {
        real = reinterpret_cast<Fn>(sdl_real("SDL_GetRelativeMouseState"));
        if (!real) return 0;
        cache.store(reinterpret_cast<void*>(real));
    }
    const uint32_t buttons = real(x, y); // drain deltas even while the game cannot see them
    if (!g_x11_raw_block.load()) return buttons;
    if (x) *x = 0;
    if (y) *y = 0;
    return 0;
}

EXPORT uint32_t SDL_GetGlobalMouseState(int* x, int* y)
{
    using Fn = uint32_t (*)(int*, int*);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load());
    if (!real) {
        real = reinterpret_cast<Fn>(sdl_real("SDL_GetGlobalMouseState"));
        if (!real) return 0;
        cache.store(reinterpret_cast<void*>(real));
    }
    const uint32_t buttons = real(x, y);
    const bool blocked = g_x11_raw_block.load();
    static SdlMousePosition position;
    sdl_freeze_position(position, blocked, x, y);
    return blocked ? 0 : buttons;
}

EXPORT void SDL_WarpMouseInWindow(void* window, int x, int y)
{
    using Fn = void (*)(void*, int, int);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load());
    if (!real) {
        real = reinterpret_cast<Fn>(sdl_real("SDL_WarpMouseInWindow"));
        if (!real) return;
        cache.store(reinterpret_cast<void*>(real));
    }
    if (!g_x11_raw_block.load()) real(window, x, y);
}

EXPORT int SDL_WarpMouseGlobal(int x, int y)
{
    using Fn = int (*)(int, int);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load());
    if (!real) {
        real = reinterpret_cast<Fn>(sdl_real("SDL_WarpMouseGlobal"));
        if (!real) return -1;
        cache.store(reinterpret_cast<void*>(real));
    }
    return g_x11_raw_block.load() ? 0 : real(x, y);
}

// SDL and native games may warp the X11 pointer directly to recenter mouse look
EXPORT int XWarpPointer(Display* display, Window src, Window dest, int src_x, int src_y,
                        unsigned int src_width, unsigned int src_height, int dest_x, int dest_y)
{
    using Fn = int (*)(Display*, Window, Window, int, int, unsigned int, unsigned int, int, int);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load());
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("XWarpPointer", "libX11.so.6"));
        if (!real) return 0;
        cache.store(reinterpret_cast<void*>(real));
    }
    if (g_x11_raw_block.load()) return 1;
    return real(display, src, dest, src_x, src_y, src_width, src_height, dest_x, dest_y);
}

// A Display that is gone has nothing to be put back on
EXPORT int XCloseDisplay(Display* dpy)
{
    pthread_mutex_lock(&g_game_pointer_grabs_lock);
    if (GamePointerGrab* grab = game_pointer_grab(dpy, false))
        memset(grab, 0, sizeof(*grab));
    pthread_mutex_unlock(&g_game_pointer_grabs_lock);
    pthread_mutex_lock(&g_xi_request_lock);
    pthread_mutex_lock(&g_xi_lock);
    for (int i = 0; i < 16; ++i) {
        if (g_xi[i].used && g_xi[i].dpy == dpy) {
            x_pointer_forget(nullptr, (Window)g_xi[i].win, false);
            g_xi[i].used = false;
        }
    }
    pthread_mutex_unlock(&g_xi_lock);
    x_pointer_forget(dpy, 0, true);
    static std::atomic<void*> s{nullptr};
    x_close_fn real = (x_close_fn)s.load(std::memory_order_acquire);
    if (!real) {
        real = (x_close_fn)x_real("XCloseDisplay", "libX11.so.6");
        if (real == (x_close_fn)&XCloseDisplay) real = nullptr;
        if (real) s.store((void*)real, std::memory_order_release);
    }
    const int result = real ? real(dpy) : 0;
    pthread_mutex_unlock(&g_xi_request_lock);
    return result;
}

EXPORT int XDestroyWindow(Display* dpy, Window win)
{
    using Fn = int (*)(Display*, Window);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load(std::memory_order_acquire));
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("XDestroyWindow", "libX11.so.6"));
        if (!real || real == &XDestroyWindow) return 0;
        cache.store(reinterpret_cast<void*>(real), std::memory_order_release);
    }

    // Destroying a window also invalidates any XI selection saved for it. Serialize
    // with XISelectEvents and the overlay's restore path before queuing the destroy
    pthread_mutex_lock(&g_xi_request_lock);
    pthread_mutex_lock(&g_xi_lock);
    for (XiRec& r : g_xi) {
        if (r.used && r.dpy == dpy && r.win == win) {
            r.used = false;
        }
    }
    pthread_mutex_unlock(&g_xi_lock);
    pthread_mutex_lock(&g_game_pointer_grabs_lock);
    if (GamePointerGrab* grab = game_pointer_grab(dpy, false)) {
        if (grab->core_requested && (grab->core_window == win || grab->core_confine_to == win)) {
            grab->core_requested = false;
            grab->core_active = false;
        }
        if (grab->xi_requested && grab->xi_window == win) {
            grab->xi_requested = false;
            grab->xi_active = false;
        }
    }
    pthread_mutex_unlock(&g_game_pointer_grabs_lock);
    x_pointer_forget(dpy, win, false);
    x_pointer_forget(nullptr, win, false);
    const int result = real(dpy, win);
    pthread_mutex_unlock(&g_xi_request_lock);
    return result;
}
// Whether the code at this address is one of the overlay's own libraries (not the shim, not the game)
static bool in_overlay_library(void* addr)
{
    Dl_info info;
    if (!addr || !dladdr(addr, &info) || !info.dli_fname) return false;
    const char* base = std::strrchr(info.dli_fname, '/');
    base = base ? base + 1 : info.dli_fname;
    return std::strncmp(base, "libat-overlay-", 14) == 0 && std::strstr(base, "-shim") == nullptr;
}

struct AtXcbCookie { unsigned int sequence; };
struct AtXcbPointerRequest { void* connection; unsigned int sequence; uint32_t window; bool used; };
static AtXcbPointerRequest g_xcb_pointer_requests[64]{};
static pthread_mutex_t g_xcb_pointer_request_lock = PTHREAD_MUTEX_INITIALIZER;
struct AtXcbGrabPointerReply {
    uint8_t response_type;
    uint8_t status;
    uint16_t sequence;
    uint32_t length;
};
struct AtXcbXiGrabReply {
    uint8_t response_type;
    uint8_t pad0;
    uint16_t sequence;
    uint32_t length;
    uint8_t status;
    uint8_t pad1[23];
};
struct AtXcbQueryPointerReply {
    uint8_t response_type;
    uint8_t same_screen;
    uint16_t sequence;
    uint32_t length;
    uint32_t root;
    uint32_t child;
    int16_t root_x, root_y, win_x, win_y;
    uint16_t mask;
    uint8_t pad0[2];
};

EXPORT AtXcbCookie xcb_query_pointer(void* connection, uint32_t window)
{
    using Fn = AtXcbCookie (*)(void*, uint32_t);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load(std::memory_order_acquire));
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("xcb_query_pointer", "libxcb.so.1"));
        if (!real) return {};
        cache.store(reinterpret_cast<void*>(real), std::memory_order_release);
    }
    const bool from_overlay = in_overlay_library(__builtin_return_address(0));
    const AtXcbCookie cookie = real(connection, window);
    if (!from_overlay) {
        pthread_mutex_lock(&g_xcb_pointer_request_lock);
        AtXcbPointerRequest& request = g_xcb_pointer_requests[cookie.sequence % 64];
        request = {connection, cookie.sequence, window, true};
        pthread_mutex_unlock(&g_xcb_pointer_request_lock);
    }
    return cookie;
}

EXPORT AtXcbQueryPointerReply* xcb_query_pointer_reply(void* connection, AtXcbCookie cookie, void** error)
{
    using Fn = AtXcbQueryPointerReply* (*)(void*, AtXcbCookie, void**);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load(std::memory_order_acquire));
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("xcb_query_pointer_reply", "libxcb.so.1"));
        if (!real) return nullptr;
        cache.store(reinterpret_cast<void*>(real), std::memory_order_release);
    }
    AtXcbQueryPointerReply* reply = real(connection, cookie, error);
    if (reply && !in_overlay_library(__builtin_return_address(0))) {
        uint32_t window = 0;
        pthread_mutex_lock(&g_xcb_pointer_request_lock);
        AtXcbPointerRequest& request = g_xcb_pointer_requests[cookie.sequence % 64];
        if (request.used && request.connection == connection && request.sequence == cookie.sequence) {
            window = request.window;
            request.used = false;
        }
        pthread_mutex_unlock(&g_xcb_pointer_request_lock);
        if (window) {
            const AtXPointerSnapshot current{nullptr, (Window)window, (Window)reply->root,
                (Window)reply->child, (double)reply->root_x, (double)reply->root_y,
                (double)reply->win_x, (double)reply->win_y, true};
            const AtXPointerSnapshot position = x_pointer_position(
                nullptr, (Window)window, current, g_x11_raw_block.load(std::memory_order_relaxed));
            if (g_x11_raw_block.load(std::memory_order_relaxed)) {
                static std::atomic<unsigned> logged{0};
                if (logged.fetch_add(1, std::memory_order_relaxed) < 4)
                    LOG("x11: xcb_query_pointer window 0x%x moved (%d,%d)->(%d,%d), returned frozen (%d,%d)",
                        window, reply->win_x, reply->win_y, reply->root_x, reply->root_y,
                        (int)position.win_x, (int)position.win_y);
            }
            reply->root = (uint32_t)position.root;
            reply->child = (uint32_t)position.child;
            reply->root_x = (int16_t)position.root_x;
            reply->root_y = (int16_t)position.root_y;
            reply->win_x = (int16_t)position.win_x;
            reply->win_y = (int16_t)position.win_y;
        }
        if (g_x11_raw_block.load(std::memory_order_relaxed))
            reply->mask &= (uint16_t)~((1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 12));
    }
    return reply;
}

EXPORT AtXcbCookie xcb_destroy_window(void* connection, uint32_t window)
{
    using Fn = AtXcbCookie (*)(void*, uint32_t);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load(std::memory_order_acquire));
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("xcb_destroy_window", "libxcb.so.1"));
        if (!real) return {};
        cache.store(reinterpret_cast<void*>(real), std::memory_order_release);
    }

    pthread_mutex_lock(&g_xi_request_lock);
    pthread_mutex_lock(&g_xi_lock);
    for (XiRec& r : g_xi) {
        if (r.used && r.win == window)
            r.used = false;
    }
    pthread_mutex_unlock(&g_xi_lock);
    const AtXcbCookie cookie = real(connection, window);
    pthread_mutex_unlock(&g_xi_request_lock);
    return cookie;
}

EXPORT AtXcbCookie xcb_grab_pointer(void* connection, uint8_t owner_events,
                                    uint32_t grab_window, uint16_t event_mask,
                                    uint8_t pointer_mode, uint8_t keyboard_mode,
                                    uint32_t confine_to, uint32_t cursor, uint32_t time)
{
    using Fn = AtXcbCookie (*)(void*, uint8_t, uint32_t, uint16_t, uint8_t, uint8_t,
                               uint32_t, uint32_t, uint32_t);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load(std::memory_order_acquire));
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("xcb_grab_pointer", "libxcb.so.1"));
        if (!real) return {};
        cache.store(reinterpret_cast<void*>(real), std::memory_order_release);
    }
    const AtXcbCookie cookie = real(connection, owner_events, grab_window, event_mask,
                                    pointer_mode, keyboard_mode, confine_to, cursor, time);
    if (!in_overlay_library(__builtin_return_address(0)))
        LOG("x11: game xcb_grab_pointer(window 0x%x, mask 0x%x, seq %u)",
            grab_window, event_mask, cookie.sequence);
    return cookie;
}

EXPORT AtXcbGrabPointerReply* xcb_grab_pointer_reply(void* connection, AtXcbCookie cookie, void** error)
{
    using Fn = AtXcbGrabPointerReply* (*)(void*, AtXcbCookie, void**);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load(std::memory_order_acquire));
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("xcb_grab_pointer_reply", "libxcb.so.1"));
        if (!real) return nullptr;
        cache.store(reinterpret_cast<void*>(real), std::memory_order_release);
    }
    AtXcbGrabPointerReply* reply = real(connection, cookie, error);
    if (!in_overlay_library(__builtin_return_address(0)))
        LOG("x11: game xcb_grab_pointer_reply(seq %u) -> %s", cookie.sequence,
            reply && reply->status == 0 ? "Success" : reply && reply->status == 1 ? "AlreadyGrabbed" :
            reply && reply->status == 2 ? "InvalidTime" : reply && reply->status == 3 ? "NotViewable" :
            reply && reply->status == 4 ? "Frozen" : "no reply");
    return reply;
}

EXPORT AtXcbCookie xcb_ungrab_pointer(void* connection, uint32_t time)
{
    using Fn = AtXcbCookie (*)(void*, uint32_t);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load(std::memory_order_acquire));
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("xcb_ungrab_pointer", "libxcb.so.1"));
        if (!real) return {};
        cache.store(reinterpret_cast<void*>(real), std::memory_order_release);
    }
    const AtXcbCookie cookie = real(connection, time);
    if (!in_overlay_library(__builtin_return_address(0)))
        LOG("x11: game xcb_ungrab_pointer(seq %u)", cookie.sequence);
    return cookie;
}

EXPORT AtXcbCookie xcb_input_xi_grab_device(void* connection, uint32_t window,
                                            uint32_t time, uint32_t cursor,
                                            uint16_t deviceid, uint8_t mode,
                                            uint8_t paired_device_mode, uint8_t owner_events,
                                            uint16_t mask_len, const uint32_t* mask)
{
    using Fn = AtXcbCookie (*)(void*, uint32_t, uint32_t, uint32_t, uint16_t, uint8_t,
                               uint8_t, uint8_t, uint16_t, const uint32_t*);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load(std::memory_order_acquire));
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("xcb_input_xi_grab_device", "libxcb-xinput.so.0"));
        if (!real) return {};
        cache.store(reinterpret_cast<void*>(real), std::memory_order_release);
    }
    const AtXcbCookie cookie = real(connection, window, time, cursor, deviceid, mode,
                                    paired_device_mode, owner_events, mask_len, mask);
    if (!in_overlay_library(__builtin_return_address(0)))
        LOG("x11: game xcb_input_xi_grab_device(device %u, window 0x%x, seq %u)",
            deviceid, window, cookie.sequence);
    return cookie;
}

EXPORT AtXcbCookie xcb_input_xi_grab_device_unchecked(void* connection, uint32_t window,
                                                      uint32_t time, uint32_t cursor,
                                                      uint16_t deviceid, uint8_t mode,
                                                      uint8_t paired_device_mode, uint8_t owner_events,
                                                      uint16_t mask_len, const uint32_t* mask)
{
    using Fn = AtXcbCookie (*)(void*, uint32_t, uint32_t, uint32_t, uint16_t, uint8_t,
                               uint8_t, uint8_t, uint16_t, const uint32_t*);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load(std::memory_order_acquire));
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("xcb_input_xi_grab_device_unchecked", "libxcb-xinput.so.0"));
        if (!real) return {};
        cache.store(reinterpret_cast<void*>(real), std::memory_order_release);
    }
    const AtXcbCookie cookie = real(connection, window, time, cursor, deviceid, mode,
                                    paired_device_mode, owner_events, mask_len, mask);
    if (!in_overlay_library(__builtin_return_address(0)))
        LOG("x11: game xcb_input_xi_grab_device_unchecked(device %u, window 0x%x, seq %u)",
            deviceid, window, cookie.sequence);
    return cookie;
}

EXPORT AtXcbXiGrabReply* xcb_input_xi_grab_device_reply(void* connection, AtXcbCookie cookie, void** error)
{
    using Fn = AtXcbXiGrabReply* (*)(void*, AtXcbCookie, void**);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load(std::memory_order_acquire));
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("xcb_input_xi_grab_device_reply", "libxcb-xinput.so.0"));
        if (!real) return nullptr;
        cache.store(reinterpret_cast<void*>(real), std::memory_order_release);
    }
    AtXcbXiGrabReply* reply = real(connection, cookie, error);
    if (!in_overlay_library(__builtin_return_address(0)))
        LOG("x11: game xcb_input_xi_grab_device_reply(seq %u) -> %s", cookie.sequence,
            reply && reply->status == 0 ? "Success" : reply && reply->status == 1 ? "AlreadyGrabbed" :
            reply && reply->status == 2 ? "InvalidTime" : reply && reply->status == 3 ? "NotViewable" :
            reply && reply->status == 4 ? "Frozen" : "no reply");
    return reply;
}

EXPORT AtXcbCookie xcb_input_xi_ungrab_device(void* connection, uint32_t time, uint16_t deviceid)
{
    using Fn = AtXcbCookie (*)(void*, uint32_t, uint16_t);
    static std::atomic<void*> cache{nullptr};
    Fn real = reinterpret_cast<Fn>(cache.load(std::memory_order_acquire));
    if (!real) {
        real = reinterpret_cast<Fn>(x_real("xcb_input_xi_ungrab_device", "libxcb-xinput.so.0"));
        if (!real) return {};
        cache.store(reinterpret_cast<void*>(real), std::memory_order_release);
    }
    const AtXcbCookie cookie = real(connection, time, deviceid);
    if (!in_overlay_library(__builtin_return_address(0)))
        LOG("x11: game xcb_input_xi_ungrab_device(device %u, seq %u)", deviceid, cookie.sequence);
    return cookie;
}

static void* our_hook_for(const char* name, void* caller)
{
    if (!name) return nullptr;
    // The overlay reads the keyboard through a wl_keyboard of its own: it must get libwayland's real
    // function, or the keys it is there to read would be kept from it as well
    if (std::strcmp(name, "wl_proxy_add_listener") == 0 && in_overlay_library(caller))
        return nullptr;
    if (in_overlay_library(caller) &&
        (std::strcmp(name, "xcb_destroy_window") == 0 ||
         std::strcmp(name, "xcb_query_pointer") == 0 ||
         std::strcmp(name, "xcb_grab_pointer") == 0 ||
         std::strcmp(name, "xcb_grab_pointer_reply") == 0 ||
         std::strcmp(name, "xcb_ungrab_pointer") == 0 ||
         std::strcmp(name, "xcb_input_xi_grab_device") == 0 ||
         std::strcmp(name, "xcb_input_xi_grab_device_unchecked") == 0 ||
         std::strcmp(name, "xcb_input_xi_grab_device_reply") == 0 ||
         std::strcmp(name, "xcb_input_xi_ungrab_device") == 0 ||
         std::strcmp(name, "xcb_query_pointer_reply") == 0))
        return nullptr;
#define M(s) if (std::strcmp(name, #s) == 0) return (void*)&s
    M(glXGetProcAddress);
    M(glXGetProcAddressARB);
    M(glXSwapBuffers);
    M(glXSwapBuffersMscOML);
    M(glXDestroyContext);
    M(glXCreateWindow);
    M(eglGetProcAddress);
    M(eglSwapBuffers);
    M(eglDestroyContext);
    M(eglGetDisplay);
    M(eglGetPlatformDisplay);
    M(eglGetPlatformDisplayEXT);
    M(eglCreateWindowSurface);
    M(eglCreatePlatformWindowSurface);
    M(eglCreatePlatformWindowSurfaceEXT);
    // a game that takes libwayland's functions with dlopen()/dlsym() (vkcube of some distributions does)
    // does not go through the symbol the loader binds, only through this
    M(wl_proxy_add_listener);
    M(wl_proxy_marshal_flags);
    M(wl_proxy_marshal_array_flags);
    M(wl_proxy_destroy);
    M(wl_display_disconnect);
    M(at_overlay_wl_keyboard_has_focus);
    M(at_overlay_wl_input_ready);
    M(at_overlay_wl_surface_scale_120);
    M(at_overlay_wl_surface_color_space);
    M(XISelectEvents);
    M(XIGrabDevice);
    M(XIUngrabDevice);
    M(XIQueryPointer);
    M(XCloseDisplay);
    M(XDestroyWindow);
    M(xcb_destroy_window);
    M(xcb_query_pointer);
    M(XGrabPointer);
    M(XUngrabPointer);
    M(xcb_grab_pointer);
    M(xcb_grab_pointer_reply);
    M(xcb_query_pointer_reply);
    M(xcb_ungrab_pointer);
    M(xcb_input_xi_grab_device);
    M(xcb_input_xi_grab_device_unchecked);
    M(xcb_input_xi_grab_device_reply);
    M(xcb_input_xi_ungrab_device);
    M(SDL_PollEvent);
    M(SDL_WaitEvent);
    M(SDL_WaitEventTimeout);
    M(SDL_PeepEvents);
    M(SDL_GetMouseState);
    M(SDL_GetRelativeMouseState);
    M(SDL_GetGlobalMouseState);
    M(SDL_WarpMouseInWindow);
    M(SDL_WarpMouseGlobal);
    M(XWarpPointer);
    M(XNextEvent);
    M(XPending);
    M(XQueryKeymap);
    M(XQueryPointer);
    M(XCheckIfEvent);
    M(XCheckTypedWindowEvent);
    M(XWindowEvent);
#undef M
    return nullptr;
}

// MonoGame resolves dlsym itself from libdl and calls the returned function
// pointer. Keep that lookup on our trampoline so subsequent SDL lookups still
// see the input hooks. Other libraries and RTLD_NEXT keep their normal lookup
static bool is_libdl_handle(void* handle)
{
    if (!handle || handle == RTLD_NEXT) return false;
    struct link_map* map = nullptr;
    if (dlinfo(handle, RTLD_DI_LINKMAP, &map) != 0 || !map || !map->l_name) return false;
    const char* base = std::strrchr(map->l_name, '/');
    base = base ? base + 1 : map->l_name;
    return std::strcmp(base, "libdl.so.2") == 0 || std::strcmp(base, "libdl.so") == 0;
}

static bool is_sdl3_symbol(void* symbol)
{
    Dl_info info{};
    if (!dladdr(symbol, &info) || !info.dli_fname)
        return false;

    const char* base = std::strrchr(info.dli_fname, '/');
    base = base ? base + 1 : info.dli_fname;
    constexpr char soname[] = "libSDL3.so";
    const size_t length = sizeof(soname) - 1;
    return std::strncmp(base, soname, length) == 0 &&
           (base[length] == '\0' || base[length] == '.');
}

EXPORT void* dlsym(void* handle, const char* name)
{
    if (!name) return real_dlsym(handle, name);
    if (std::strcmp(name, "dlsym") == 0 && is_libdl_handle(handle)) {
        LOG("x11: libdl dlsym lookup uses the overlay trampoline");
        return real_dlsym(handle, name) ? reinterpret_cast<void*>(&dlsym) : nullptr;
    }
    if (void* ours = our_hook_for(name, __builtin_return_address(0))) {
        // SDL exposes optional entry points; do not invent one for an older SDL
        if (std::strncmp(name, "SDL_", 4) == 0) {
            void* actual = handle == RTLD_DEFAULT ? sdl_real(name) : real_dlsym(handle, name);
            // sdl2-compat resolves the SDL3 implementation by name
            if (!actual || is_sdl3_symbol(actual))
                return actual;
            LOG("x11: SDL input hook resolved: %s", name);
        }
        return ours;
    }
    return real_dlsym(handle, name);
}

EXPORT void* dlvsym(void* handle, const char* name, const char* version)
{
    if (!name) return real_dlvsym(handle, name, version);
    if (std::strcmp(name, "dlsym") == 0 && is_libdl_handle(handle))
        return real_dlvsym(handle, name, version) ? reinterpret_cast<void*>(&dlsym) : nullptr;
    if (void* ours = our_hook_for(name, __builtin_return_address(0))) {
        if (std::strncmp(name, "SDL_", 4) == 0) {
            void* actual = real_dlvsym(handle == RTLD_DEFAULT ? RTLD_NEXT : handle, name, version);
            // sdl2-compat resolves the SDL3 implementation by name
            if (!actual || is_sdl3_symbol(actual))
                return actual;
        }
        return ours;
    }
    return real_dlvsym(handle, name, version);
}

