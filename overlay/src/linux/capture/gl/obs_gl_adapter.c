/******************************************************************************
    at-overlay - in-game overlay for AurexTranslator

    Copyright (C) 2026 by Daniil Nabiulin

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

/* AT symbol/overlay adapter around the pristine obs-vkcapture GL injector */
#define gl_capture at_obs_gl_capture
#define eglGetProcAddress at_obs_eglGetProcAddress
#define eglDestroyContext at_obs_eglDestroyContext
#define eglSwapBuffers at_obs_eglSwapBuffers
#define eglCreateWindowSurface at_obs_eglCreateWindowSurface
#define glXGetProcAddress at_obs_glXGetProcAddress
#define glXGetProcAddressARB at_obs_glXGetProcAddressARB
#define glXDestroyContext at_obs_glXDestroyContext
#define glXCreateWindow at_obs_glXCreateWindow
#define glXSwapBuffers at_obs_glXSwapBuffers
#define glXSwapBuffersMscOML at_obs_glXSwapBuffersMscOML
#define obs_vkcapture_eglGetProcAddress at_obs_egl_proc_map
#define obs_vkcapture_glXGetProcAddress at_obs_glx_proc_map
#include "../../../../third_party/obs-vkcapture/glinject.c"
#include <pthread.h>
#undef gl_capture
#undef eglGetProcAddress
#undef eglDestroyContext
#undef eglSwapBuffers
#undef eglCreateWindowSurface
#undef glXGetProcAddress
#undef glXGetProcAddressARB
#undef glXDestroyContext
#undef glXCreateWindow
#undef glXSwapBuffers
#undef glXSwapBuffersMscOML
#undef obs_vkcapture_eglGetProcAddress
#undef obs_vkcapture_glXGetProcAddress

#include "../../backends/overlay_gl_bridge.h"

void *glXGetProcAddressARB(const char *name);
static void at_obs_gl_capture(void *display, void *surface, bool glx);
extern void at_overlay_gl_context_destroyed(void);
extern void capture_gpu_frame_delivered(void);
extern bool capture_frame_requested(void);
extern bool capture_write_frame(int, int, const void *, int);
extern void capture_frame_delivered(void);
extern void capture_frame_capture_started(void);
extern void capture_set_method(const char *method);
extern bool capture_gpu_fallback_requested(void);

static bool at_gl_cpu_active = false;
static bool at_gl_gpu_request = false;
static bool at_glx_dri3_unavailable = false;
#include "opengl_cpu_fallback.inc"

static unsigned at_egl_swap_passthrough(void *display, void *surface)
{
    typedef unsigned (*swap_fn)(void *, void *);
    static swap_fn real_swap;
    static bool resolved;
    if (!resolved) {
        real_swap = (swap_fn)dlsym(RTLD_NEXT, "eglSwapBuffers");
        resolved = true;
    }
    return real_swap ? real_swap(display, surface) : 0;
}

static void at_glx_swap_passthrough(void *display, void *drawable)
{
    typedef void (*swap_fn)(void *, void *);
    static swap_fn real_swap;
    static bool resolved;
    if (!resolved) {
        real_swap = (swap_fn)dlsym(RTLD_NEXT, "glXSwapBuffers");
        resolved = true;
    }
    if (real_swap) real_swap(display, drawable);
}

static int64_t at_glx_swap_msc_passthrough(void *display, void *drawable,
        int64_t target_msc, int64_t divisor, int64_t remainder)
{
    typedef int64_t (*swap_fn)(void *, void *, int64_t, int64_t, int64_t);
    static swap_fn real_swap;
    static bool resolved;
    if (!resolved) {
        real_swap = (swap_fn)dlsym(RTLD_NEXT, "glXSwapBuffersMscOML");
        resolved = true;
    }
    return real_swap ? real_swap(display, drawable, target_msc, divisor, remainder) : -1;
}

static bool at_gl_uses_zink(void)
{
    static int uses_zink = -1;
    if (uses_zink < 0) {
        const GLubyte *renderer = gl_f.GetString ? gl_f.GetString(GL_RENDERER) : NULL;
        uses_zink = renderer && strncmp((const char *)renderer, "zink", 4) == 0;
        if (uses_zink)
            hlog("OpenGL is running on Zink; deferring capture and HUD to Vulkan");
    }
    return uses_zink != 0;
}

static void at_prepare_glx_capture(void)
{
    /* obs-vkcapture's GLX exporter requires the X11 DRI3 extension */
    static bool prepared;
    if (prepared) return;

    /* This adapter owns the OpenGL route; do not let a global vkcapture
     * setting redirect OpenGL through Vulkan */
    unsetenv("OBS_VKCAPTURE_GLVULKAN");

    typedef void *(*x_open_display_fn)(const char *);
    typedef int (*x_query_extension_fn)(void *, const char *, int *, int *, int *);
    typedef int (*x_close_display_fn)(void *);
    static void *x11 = NULL;
    static x_open_display_fn x_open_display = NULL;
    static x_query_extension_fn x_query_extension = NULL;
    static x_close_display_fn x_close_display = NULL;
    static int dri3_available = -1;

    if (dri3_available < 0) {
        x11 = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
        if (x11) {
            x_open_display = (x_open_display_fn)real_dlsym(x11, "XOpenDisplay");
            x_query_extension = (x_query_extension_fn)real_dlsym(x11, "XQueryExtension");
            x_close_display = (x_close_display_fn)real_dlsym(x11, "XCloseDisplay");
        }
        if (x_open_display && x_query_extension && x_close_display) {
            void *display = x_open_display(NULL);
            if (display) {
                int opcode = 0, event = 0, error = 0;
                dri3_available = x_query_extension(display, "DRI3", &opcode, &event, &error);
                x_close_display(display);
            }
        }
        if (dri3_available < 0) dri3_available = 0;
    }

    if (dri3_available) {
        hlog("GLX capture: DRI3 available; using upstream GLX GPU export");
    } else {
        at_glx_dri3_unavailable = true;
        hlog("GLX capture: DRI3 unavailable; using AT CPU fallback");
    }
    prepared = true;
}

static void at_capture_gl(void *display, void *surface, bool glx)
{
    capture_update_socket();
    if (at_gl_cpu_active && capture_should_stop()) {
        gl_cpu_async_free();
        capture_stop();
        at_gl_cpu_active = false;
        return;
    }

    if (!at_gl_cpu_active && capture_should_stop()) {
        at_gl_gpu_request = false;
        at_obs_gl_capture(display, surface, glx);
        return;
    }

    if (!at_gl_cpu_active && (capture_should_init() || capture_ready()) &&
        ((glx && at_glx_dri3_unavailable) ||
         capture_gpu_fallback_requested() || !data.valid)) {
        gl_free();
        at_gl_cpu_active = true;
        hlog("OpenGL GPU capture failed; switching to CPU readback");
    }

    if (at_gl_cpu_active) {
        if (capture_should_init()) {
            capture_frame_capture_started();
            capture_set_method("CPU");
        }
        if (capture_ready()) {
            data.display = display;
            data.surface = surface;
            int width = 0, height = 0;
            querySurface(&width, &height);
            if (width > 0 && height > 0)
                gl_cpu_capture_frame(width, height, glx);
        }
        return;
    }

    if (!at_gl_gpu_request && capture_ready())
        at_gl_gpu_request = capture_frame_requested();
    const bool requested = at_gl_gpu_request;
    if (!data.valid || !(capture_should_init() || requested))
        return;

    at_obs_gl_capture(display, surface, glx);
    if (capture_ready() && requested) {
        /* Finish the export copy before the separate AT process imports it
         * The next copy waits for AT's next frame request */
        void (*finish)(void) = glx ? (void (*)(void))glx_f.GetProcAddress("glFinish")
                                  : (void (*)(void))egl_f.GetProcAddress("glFinish");
        if (finish) {
            finish();
            capture_gpu_frame_delivered();
            at_gl_gpu_request = false;
        }
    }
}

static void *at_glx_current_context(void)
{
    void *(*get_context)(void) = (void *(*)(void))glx_f.GetProcAddress(
            "glXGetCurrentContext");
    return get_context ? get_context() : NULL;
}

/* A GLX 1.3 application presents to a GLXWindow made by glXCreateWindow(), whose id is not
 * the X window's, while the pointer has to be asked about the X window. Remember the pairs
 * (a handful: games make one or two). A plain glXMakeCurrent(window) drawable is the window */
#define GLX_WINDOW_SLOTS 16
static struct { unsigned long glx_window; unsigned long window; } glx_windows[GLX_WINDOW_SLOTS];
static unsigned glx_windows_next;
static pthread_mutex_t glx_windows_lock = PTHREAD_MUTEX_INITIALIZER;

static void glx_window_remember(unsigned long glx_window, unsigned long window)
{
    pthread_mutex_lock(&glx_windows_lock);
    glx_windows[glx_windows_next % GLX_WINDOW_SLOTS].glx_window = glx_window;
    glx_windows[glx_windows_next % GLX_WINDOW_SLOTS].window = window;
    ++glx_windows_next;
    pthread_mutex_unlock(&glx_windows_lock);
}

static uint32_t glx_x11_window(unsigned long drawable)
{
    unsigned long window = drawable;

    pthread_mutex_lock(&glx_windows_lock);
    for (unsigned i = 0; i < GLX_WINDOW_SLOTS; ++i) {
        if (glx_windows[i].glx_window == drawable) {
            window = glx_windows[i].window;
            break;
        }
    }
    pthread_mutex_unlock(&glx_windows_lock);

    return (uint32_t)window;
}

/* EGL: what the display and the window surface were made from. The display decides the
 * platform (X11 window / Wayland connection), the surface carries the X11 window */
#define EGL_SLOTS 16
#define EGL_PLATFORM_X11_KHR     0x31D5
#define EGL_PLATFORM_WAYLAND_KHR 0x31D8

static struct { void *display; void *wl_display; } egl_displays[EGL_SLOTS];
static struct { void *surface; unsigned long window; void *wl_surface; } egl_surfaces[EGL_SLOTS];
static unsigned egl_displays_next, egl_surfaces_next;
static pthread_mutex_t egl_lock = PTHREAD_MUTEX_INITIALIZER;

static void egl_display_remember(void *display, void *wl_display)
{
    if (!display)
        return;

    pthread_mutex_lock(&egl_lock);
    egl_displays[egl_displays_next % EGL_SLOTS].display = display;
    egl_displays[egl_displays_next % EGL_SLOTS].wl_display = wl_display;
    ++egl_displays_next;
    pthread_mutex_unlock(&egl_lock);
}

static void egl_surface_remember(void *surface, unsigned long window, void *wl_surface)
{
    if (!surface)
        return;

    pthread_mutex_lock(&egl_lock);
    egl_surfaces[egl_surfaces_next % EGL_SLOTS].surface = surface;
    egl_surfaces[egl_surfaces_next % EGL_SLOTS].window = window;
    egl_surfaces[egl_surfaces_next % EGL_SLOTS].wl_surface = wl_surface;
    ++egl_surfaces_next;
    pthread_mutex_unlock(&egl_lock);
}

/* wl_egl_window (wayland-egl-backend.h, shared by Mesa and the NVIDIA wayland EGL): since
 * version 3 it carries the wl_surface it was made from */
struct at_wl_egl_window {
    intptr_t version;
    int width, height, dx, dy, attached_width, attached_height;
    void *driver_private;
    void *resize_callback;
    void *destroy_window_callback;
    void *surface;
};

static bool egl_display_is_wayland(void *display)
{
    bool wayland = false;
    pthread_mutex_lock(&egl_lock);
    for (unsigned i = 0; i < EGL_SLOTS; ++i) {
        if (egl_displays[i].display == display && egl_displays[i].wl_display)
            wayland = true;
    }
    pthread_mutex_unlock(&egl_lock);
    return wayland;
}

/* The Wayland surface behind a wl_egl_window */
static void *egl_wl_surface_of(const void *wl_egl_window)
{
    const struct at_wl_egl_window *w = (const struct at_wl_egl_window *)wl_egl_window;
    return (w && w->version >= 3) ? w->surface : NULL;
}

/* What the platform variants of eglCreate*WindowSurface get: on X11 a pointer to the Window,
 * on Wayland the wl_egl_window* itself (not a pointer to it) */
static void egl_platform_window(void *display, void *native_window, unsigned long *x11_window,
                                void **wl_surface)
{
    *x11_window = 0;
    *wl_surface = NULL;
    if (!native_window)
        return;

    if (egl_display_is_wayland(display))
        *wl_surface = egl_wl_surface_of(native_window);
    else
        *x11_window = *(unsigned long *)native_window;
}

static void egl_native_for(void *display, void *surface, uint32_t *x11_window, void **wl_display,
                           void **wl_surface)
{
    pthread_mutex_lock(&egl_lock);
    for (unsigned i = 0; i < EGL_SLOTS; ++i) {
        if (egl_displays[i].display == display)
            *wl_display = egl_displays[i].wl_display;
        if (egl_surfaces[i].surface == surface) {
            *x11_window = (uint32_t)egl_surfaces[i].window;
            *wl_surface = egl_surfaces[i].wl_surface;
        }
    }
    pthread_mutex_unlock(&egl_lock);
}

/* eglGetDisplay() takes either an X11 Display* or a wl_display*; Mesa tells them apart by
 * the first word of a wl_display, which is a pointer to wl_display_interface */
static bool is_wl_display(void *native)
{
    if (!native)
        return false;
    void *iface = real_dlsym(RTLD_DEFAULT, "wl_display_interface");
    return iface && *(void **)native == iface;
}

static void at_draw(void *display, void *surface, bool glx)
{
    if (getenv("AT_OVERLAY_DISABLE_DRAW")) return;
    data.display = display;
    data.surface = surface;
    int width = 0, height = 0;
    querySurface(&width, &height);
    if (width <= 0 || height <= 0) return;

    struct at_gl_fb_funcs fb = {0};
    fb.GetIntegerv = (void (*)(unsigned, int *))gl_f.GetIntegerv;
    fb.BindFramebuffer = (void (*)(unsigned, unsigned))gl_f.BindFramebuffer;
    const char *version = gl_f.GetString ? (const char *)gl_f.GetString(GL_VERSION) : NULL;
    if (version && version[0] >= '3' && version[0] <= '9') {
        fb.IsEnabled = gl_f.IsEnabled;
        fb.Disable = gl_f.Disable;
        fb.Enable = gl_f.Enable;
    }
    fb.GetCurrentContext = glx ? NULL : egl_f.GetCurrentContext;
    if (glx) {
        /* The upstream injector does not need this function; the AT renderer does */
        fb.GetCurrentContext = at_glx_current_context;
    }
    if (glx)
        fb.x11_window = glx_x11_window((unsigned long)surface);
    else
        egl_native_for(display, surface, &fb.x11_window, &fb.wl_display, &fb.wl_surface);
    at_overlay_gl_draw(width, height, &fb);
}

unsigned eglSwapBuffers(void *display, void *surface)
{
    if (!gl_init_funcs(false)) {
        static bool logged;
        if (!logged) { hlog("EGL function initialization failed; passing swap through"); logged = true; }
        return at_egl_swap_passthrough(display, surface);
    }
    if (!at_gl_uses_zink()) {
        at_capture_gl(display, surface, false);
        at_draw(display, surface, false);
    }
    return egl_f.SwapBuffers(display, surface);
}

void glXSwapBuffers(void *display, void *drawable)
{
    at_prepare_glx_capture();
    if (!gl_init_funcs(true)) {
        static bool logged;
        if (!logged) { hlog("GLX function initialization failed; passing swap through"); logged = true; }
        at_glx_swap_passthrough(display, drawable);
        return;
    }
    if (!at_gl_uses_zink()) {
        at_capture_gl(display, drawable, true);
        at_draw(display, drawable, true);
    }
    glx_f.SwapBuffers(display, drawable);
}

int64_t glXSwapBuffersMscOML(void *display, void *drawable,
                            int64_t target_msc, int64_t divisor,
                            int64_t remainder)
{
    at_prepare_glx_capture();
    if (!gl_init_funcs(true)) {
        static bool logged;
        if (!logged) { hlog("GLX MSC function initialization failed; passing swap through"); logged = true; }
        return at_glx_swap_msc_passthrough(display, drawable, target_msc, divisor, remainder);
    }
    if (!at_gl_uses_zink()) {
        at_capture_gl(display, drawable, true);
        at_draw(display, drawable, true);
    }
    return glx_f.SwapBuffersMscOML(display, drawable, target_msc, divisor,
                                   remainder);
}

unsigned eglDestroyContext(void *display, void *context)
{
    gl_cpu_context_destroyed(context);
    at_overlay_gl_context_destroyed();
    return at_obs_eglDestroyContext(display, context);
}

void glXDestroyContext(void *display, void *context)
{
    gl_cpu_context_destroyed(context);
    at_overlay_gl_context_destroyed();
    at_obs_glXDestroyContext(display, context);
}

unsigned long glXCreateWindow(void *display, void *config, unsigned long win,
                              const int *attribList)
{
    if (!gl_init_funcs(true)) return 0;
    gl_free();

    /* obs-vkcapture's internal GLX function table declares this as bool,
     * but GLX returns an XID-sized GLXWindow. Call the real function with
     * the correct ABI so the handle is not truncated */
    typedef unsigned long (*create_window_fn)(void *, void *, unsigned long,
                                               const int *);
    create_window_fn create_window = (create_window_fn)glx_f.CreateWindow;
    const unsigned long drawable = create_window ? create_window(display, config, win, attribList) : 0;
    if (drawable)
        glx_window_remember(drawable, win);
    
    return drawable;
}

static pthread_once_t at_egl_once = PTHREAD_ONCE_INIT;
static void *at_egl_library;

static void at_open_egl(void)
{
    at_egl_library = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_LOCAL);
}

static void *at_egl_lookup(const char *name)
{
    pthread_once(&at_egl_once, at_open_egl);
    if (!at_egl_library)
        return NULL;
    
    void *symbol = real_dlsym(at_egl_library, name);
    if (symbol)
        return symbol;

    typedef void *(*get_proc_fn)(const char *);
    get_proc_fn get_proc = (get_proc_fn)real_dlsym(at_egl_library, "eglGetProcAddress");
    return get_proc ? get_proc(name) : NULL;
}

void *eglGetDisplay(void *native_display)
{
    typedef void *(*egl_fn)(void *);
    egl_fn real = (egl_fn)at_egl_lookup("eglGetDisplay");
    if (!real)
        return NULL;

    void *display = real(native_display);
    egl_display_remember(display, is_wl_display(native_display) ? native_display : NULL);
    return display;
}

void *eglGetPlatformDisplay(unsigned platform, void *native_display, const void *attribs)
{
    typedef void *(*egl_fn)(unsigned, void *, const void *);
    egl_fn real = (egl_fn)at_egl_lookup("eglGetPlatformDisplay");
    if (!real)
        return NULL;

    void *display = real(platform, native_display, attribs);
    egl_display_remember(display, platform == EGL_PLATFORM_WAYLAND_KHR ? native_display : NULL);
    return display;
}

void *eglGetPlatformDisplayEXT(unsigned platform, void *native_display, const int *attribs)
{
    typedef void *(*egl_fn)(unsigned, void *, const int *);
    egl_fn real = (egl_fn)at_egl_lookup("eglGetPlatformDisplayEXT");
    if (!real)
        return NULL;

    void *display = real(platform, native_display, attribs);
    egl_display_remember(display, platform == EGL_PLATFORM_WAYLAND_KHR ? native_display : NULL);
    return display;
}

void *eglCreateWindowSurface(void *display, void *config, unsigned long native_window, const int *attribs)
{
    typedef void *(*egl_fn)(void *, void *, unsigned long, const int *);
    egl_fn real = (egl_fn)at_egl_lookup("eglCreateWindowSurface");
    if (!real)
        return NULL;

    void *surface = real(display, config, native_window, attribs);
    /* a Window on X11, a wl_egl_window* on Wayland */
    const bool wayland = egl_display_is_wayland(display);
    egl_surface_remember(surface, wayland ? 0 : native_window,
                         wayland ? egl_wl_surface_of((void *)native_window) : NULL);
    return surface;
}

/* the platform variants take a pointer to the native window (a Window on X11) */
void *eglCreatePlatformWindowSurface(void *display, void *config, void *native_window, const void *attribs)
{
    typedef void *(*egl_fn)(void *, void *, void *, const void *);
    egl_fn real = (egl_fn)at_egl_lookup("eglCreatePlatformWindowSurface");
    if (!real)
        return NULL;

    void *surface = real(display, config, native_window, attribs);
    unsigned long x11_window;
    void *wl_surface;
    egl_platform_window(display, native_window, &x11_window, &wl_surface);
    egl_surface_remember(surface, x11_window, wl_surface);
    return surface;
}

void *eglCreatePlatformWindowSurfaceEXT(void *display, void *config, void *native_window, const int *attribs)
{
    typedef void *(*egl_fn)(void *, void *, void *, const int *);
    egl_fn real = (egl_fn)at_egl_lookup("eglCreatePlatformWindowSurfaceEXT");
    if (!real)
        return NULL;

    void *surface = real(display, config, native_window, attribs);
    unsigned long x11_window;
    void *wl_surface;
    egl_platform_window(display, native_window, &x11_window, &wl_surface);
    egl_surface_remember(surface, x11_window, wl_surface);
    return surface;
}

void *eglGetProcAddress(const char *name)
{
    if (!strcmp(name, "eglSwapBuffers")) return (void *)eglSwapBuffers;
    if (!strcmp(name, "eglGetProcAddress")) return (void *)eglGetProcAddress;
    if (!strcmp(name, "eglDestroyContext")) return (void *)eglDestroyContext;
    if (!strcmp(name, "eglCreatePlatformWindowSurfaceEXT")) return (void *)eglCreatePlatformWindowSurfaceEXT;
    if (!strcmp(name, "eglCreatePlatformWindowSurface")) return (void *)eglCreatePlatformWindowSurface;
    if (!strcmp(name, "eglCreateWindowSurface")) return (void *)eglCreateWindowSurface;
    if (!strcmp(name, "eglGetPlatformDisplayEXT")) return (void *)eglGetPlatformDisplayEXT;
    if (!strcmp(name, "eglGetPlatformDisplay")) return (void *)eglGetPlatformDisplay;
    if (!strcmp(name, "eglGetDisplay")) return (void *)eglGetDisplay;
    return at_obs_eglGetProcAddress(name);
}

void *glXGetProcAddress(const char *name)
{
    at_prepare_glx_capture();
    if (!strcmp(name, "glXSwapBuffers")) return (void *)glXSwapBuffers;
    if (!strcmp(name, "glXSwapBuffersMscOML")) return (void *)glXSwapBuffersMscOML;
    if (!strcmp(name, "glXDestroyContext")) return (void *)glXDestroyContext;
    if (!strcmp(name, "glXCreateWindow")) return (void *)glXCreateWindow;
    if (!strcmp(name, "glXGetProcAddress")) return (void *)glXGetProcAddress;
    if (!strcmp(name, "glXGetProcAddressARB")) return (void *)glXGetProcAddressARB;
    return at_obs_glXGetProcAddress(name);
}

void *glXGetProcAddressARB(const char *name)
{
    at_prepare_glx_capture();
    return glXGetProcAddress(name);
}

void *obs_vkcapture_eglGetProcAddress(const char *name)
{
    if (!strcmp(name, "eglGetProcAddress")) return (void *)eglGetProcAddress;
    if (!strcmp(name, "eglSwapBuffers")) return (void *)eglSwapBuffers;
    if (!strcmp(name, "eglDestroyContext")) return (void *)eglDestroyContext;
    if (!strcmp(name, "eglCreatePlatformWindowSurfaceEXT")) return (void *)eglCreatePlatformWindowSurfaceEXT;
    if (!strcmp(name, "eglCreatePlatformWindowSurface")) return (void *)eglCreatePlatformWindowSurface;
    if (!strcmp(name, "eglCreateWindowSurface")) return (void *)eglCreateWindowSurface;
    if (!strcmp(name, "eglGetPlatformDisplayEXT")) return (void *)eglGetPlatformDisplayEXT;
    if (!strcmp(name, "eglGetPlatformDisplay")) return (void *)eglGetPlatformDisplay;
    if (!strcmp(name, "eglGetDisplay")) return (void *)eglGetDisplay;
    return at_obs_egl_proc_map(name);
}

void *obs_vkcapture_glXGetProcAddress(const char *name)
{
    if (!strcmp(name, "glXGetProcAddress")) return (void *)glXGetProcAddress;
    if (!strcmp(name, "glXGetProcAddressARB")) return (void *)glXGetProcAddressARB;
    if (!strcmp(name, "glXSwapBuffers")) return (void *)glXSwapBuffers;
    if (!strcmp(name, "glXSwapBuffersMscOML")) return (void *)glXSwapBuffersMscOML;
    if (!strcmp(name, "glXDestroyContext")) return (void *)glXDestroyContext;
    if (!strcmp(name, "glXCreateWindow")) return (void *)glXCreateWindow;
    return at_obs_glx_proc_map(name);
}

void *at_overlay_resolve_hook(const char *name)
{
    if (!strcmp(name, "eglGetProcAddress")) return (void *)eglGetProcAddress;
    if (!strcmp(name, "eglSwapBuffers")) return (void *)eglSwapBuffers;
    if (!strcmp(name, "eglDestroyContext")) return (void *)eglDestroyContext;
    if (!strcmp(name, "eglCreatePlatformWindowSurfaceEXT")) return (void *)eglCreatePlatformWindowSurfaceEXT;
    if (!strcmp(name, "eglCreatePlatformWindowSurface")) return (void *)eglCreatePlatformWindowSurface;
    if (!strcmp(name, "eglCreateWindowSurface")) return (void *)eglCreateWindowSurface;
    if (!strcmp(name, "eglGetPlatformDisplayEXT")) return (void *)eglGetPlatformDisplayEXT;
    if (!strcmp(name, "eglGetPlatformDisplay")) return (void *)eglGetPlatformDisplay;
    if (!strcmp(name, "eglGetDisplay")) return (void *)eglGetDisplay;
    if (!strcmp(name, "glXGetProcAddress")) return (void *)glXGetProcAddress;
    if (!strcmp(name, "glXGetProcAddressARB")) return (void *)glXGetProcAddressARB;
    if (!strcmp(name, "glXSwapBuffers")) return (void *)glXSwapBuffers;
    if (!strcmp(name, "glXSwapBuffersMscOML")) return (void *)glXSwapBuffersMscOML;
    if (!strcmp(name, "glXDestroyContext")) return (void *)glXDestroyContext;
    if (!strcmp(name, "glXCreateWindow")) return (void *)glXCreateWindow;
    return NULL;
}
