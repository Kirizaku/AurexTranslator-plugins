/******************************************************************************
 *   at-overlay - in-game overlay for AurexTranslator
 *
 *   Copyright (C) 2026 by Daniil Nabiulin
 *
 *   This program is free software; you can redistribute it and/or modify
 *   it under the terms of the GNU General Public License as published by
 *   the Free Software Foundation; either version 2 of the License, or
 *   (at your option) any later version.
 *
 *   This program is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *   GNU General Public License for more details.
 *
 *   You should have received a copy of the GNU General Public License
 *   along with this program.  If not, see <http://www.gnu.org/licenses/>.
 ******************************************************************************/

// Mouse position and buttons on native Wayland (also Wine's Wayland driver)
//
// Wayland has no "where is the pointer" query: the compositor sends it to the
// client that owns the focused surface. So the layer asks the compositor, over
// the game's own connection, for a wl_pointer of its own. The events of that
// pointer are put in a private queue (a proxy wrapper of the wl_display set to
// that queue), so the game's event loop neither sees nor dispatches them, and
// the game's own wl_pointer is untouched: this is read only. The queue is
// emptied from the render thread once per frame
//
// The shim (LD_PRELOAD) keeps the pointer events from the game from inside its
// process, so no cover surface over its window is needed. Without the shim the
// overlay cannot take the pointer and at_input_wl_capture fails

#define _GNU_SOURCE

#include "overlay_input.h"
#include "utils.h"

#include <errno.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct wl_interface_head {
    const char *name;
    int version;
};

#define WL_DISPLAY_GET_REGISTRY 1
#define WL_REGISTRY_BIND        0
#define WL_SEAT_GET_POINTER     0
#define WL_SEAT_CAP_POINTER     1u
#define WL_SEAT_GET_KEYBOARD    1
#define WL_SEAT_CAP_KEYBOARD    2u

#define BTN_LEFT   0x110
#define BTN_RIGHT  0x111
#define BTN_MIDDLE 0x112

#define WL_POINTER_BUTTON_PRESSED 1
#define WL_MARSHAL_FLAG_DESTROY 1u

static struct {
    void *(*create_wrapper)(void *);
    void (*wrapper_destroy)(void *);
    void *(*create_queue)(void *);
    void (*queue_destroy)(void *);
    void (*set_queue)(void *, void *);
    void *(*marshal_flags)(void *, uint32_t, const void *, uint32_t, uint32_t, ...);
    int (*add_listener)(void *, void (**)(void), void *);
    uint32_t (*get_version)(void *);
    void (*proxy_destroy)(void *);
    int (*dispatch_pending)(void *, void *);

    const void *registry_interface;
    const void *seat_interface;
    const void *pointer_interface;
    const void *keyboard_interface;
    int (*flush)(void *);
} wl;

/* what the capture needs from the registry */
static struct {
    uint32_t enter_serial;
    bool hooked;        /* the shim keeps the pointer from the game */
} cap;

struct wl_message_def {
    const char *name;
    const char *signature;
    const void **types;
};
struct wl_interface_def {
    const char *name;
    int version;
    int method_count;
    const struct wl_message_def *methods;
    int event_count;
    const struct wl_message_def *events;
};

static const void *no_types[2];

/* zwp_relative_pointer_v1 (unstable, but frozen in practice): what a locked pointer (a shooter) moves by
 * With the pointer locked the compositor sends no absolute position, only this and the buttons */
static const struct wl_interface_def zwp_relative_pointer_v1_interface_def;
static const void *rel_get_types[2];   /* filled in at load: new zwp_relative_pointer_v1, wl_pointer */
static const struct wl_message_def rel_manager_methods[] = {
    { "destroy", "", no_types },
    { "get_relative_pointer", "no", rel_get_types },
};
static const struct wl_interface_def zwp_relative_pointer_manager_v1_interface_def = {
    "zwp_relative_pointer_manager_v1", 1, 2, rel_manager_methods, 0, NULL,
};
static const struct wl_message_def rel_methods[] = {
    { "destroy", "", no_types },
};
static const struct wl_message_def rel_events[] = {
    { "relative_motion", "uuffff", no_types },
};
static const struct wl_interface_def zwp_relative_pointer_v1_interface_def = {
    "zwp_relative_pointer_v1", 1, 1, rel_methods, 1, rel_events,
};
static void *rel_manager;
static void *rel_pointer;
static double rel_dx, rel_dy;   /* what it moved since the last poll, in the surface's units */
static uint32_t seat_caps;

static struct {
    void *display;
    void *wrapper;
    void *queue;
    void *registry;
    void *seat;
    void *pointer;
    void *keyboard;

    bool moved;     /* an absolute position came since the last poll */
    bool locked;    /* motion comes only as relative: the game has the pointer locked (and chose its cursor) */
    bool inside;
    bool keyboard_focused;
    bool focus_lost;
    void *lost_focus_surface;
    int x, y;
    uint32_t buttons;
    double wheel_x, wheel_y;
} st;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_tried;
static unsigned setup_failures;
static bool disconnect_callback_registered;
static bool pointer_ready_reported;

// ===============================================================
// Pointer listeners
// ===============================================================

// libwayland calls these listeners from the thread that dispatches the queue

static void pointer_enter(void *d, void *p, uint32_t serial, void *surface, int32_t sx, int32_t sy)
{
    (void)d; (void)surface;
    st.inside = true;
    cap.enter_serial = serial;
    if (cap.hooked)
        wl.marshal_flags(p, 0, NULL, wl.get_version(p), 0, serial, NULL, 0, 0);
    st.x = sx / 256;   /* wl_f/sixed_t: 24.8 */
    st.y = sy / 256;
    st.moved = true;
}

static void pointer_leave(void *d, void *p, uint32_t serial, void *surface)
{
    (void)d; (void)p; (void)serial; (void)surface;
    cap.enter_serial = 0;
    st.inside = false;
    st.buttons = 0;
}

static void pointer_motion(void *d, void *p, uint32_t time, int32_t sx, int32_t sy)
{
    (void)d; (void)p; (void)time;
    /* the pointer may already have been over the game when ours was created; not every
     * compositor sends an enter then, so motion also means "inside" */
    st.inside = true;
    st.x = sx / 256;
    st.y = sy / 256;
    st.moved = true;
}

static void pointer_button(void *d, void *p, uint32_t serial, uint32_t time, uint32_t button,
                           uint32_t state)
{
    (void)d; (void)p; (void)serial; (void)time;
    uint32_t flag = button == BTN_LEFT ? AT_INPUT_BUTTON_LEFT :
    button == BTN_RIGHT ? AT_INPUT_BUTTON_RIGHT :
    button == BTN_MIDDLE ? AT_INPUT_BUTTON_MIDDLE : 0;
    if (state == WL_POINTER_BUTTON_PRESSED)
        st.buttons |= flag;
    else
        st.buttons &= ~flag;
}

static void pointer_axis(void *d, void *p, uint32_t t, uint32_t a, int32_t v)
{
    (void)d; (void)p; (void)t;
    /* Wayland axis values are 24.8 fixed-point surface units, typically 10 per notch
     * Positive vertical values point down; ImGui's wheel points up */
    if (a == 0) st.wheel_y -= (double)v / (256.0 * 10.0);
    else if (a == 1) st.wheel_x -= (double)v / (256.0 * 10.0);
}
static void pointer_frame(void *d, void *p)
{ (void)d; (void)p; }
static void pointer_axis_source(void *d, void *p, uint32_t s)
{ (void)d; (void)p; (void)s; }
static void pointer_axis_stop(void *d, void *p, uint32_t t, uint32_t a)
{ (void)d; (void)p; (void)t; (void)a; }
static void pointer_axis_discrete(void *d, void *p, uint32_t a, int32_t v)
{ (void)d; (void)p; (void)a; (void)v; }

/* wl_pointer_listener, version 5 (the events above are all of them up to that version) */
static void (*const pointer_listener[])(void) = {
    (void (*)(void))pointer_enter,
    (void (*)(void))pointer_leave,
    (void (*)(void))pointer_motion,
    (void (*)(void))pointer_button,
    (void (*)(void))pointer_axis,
    (void (*)(void))pointer_frame,
    (void (*)(void))pointer_axis_source,
    (void (*)(void))pointer_axis_stop,
    (void (*)(void))pointer_axis_discrete,
};


// ===============================================================
// Keyboard input
// ===============================================================

/* The keys come from a wl_keyboard of our own, like the pointer (the game's is not touched here;
 * keeping the keys from the game is the shim's job, see at_input_wl_block_keys). libxkbcommon turns
 * a key into the character typed with the layout that is on; it is loaded when the compositor
 * sends the keymap */

static struct {
    void *lib;
    bool tried;
    void *context;
    void *keymap;
    void *state;
    void *(*context_new)(int);
    void *(*keymap_new_from_string)(void *, const char *, int, int);
    void (*keymap_unref)(void *);
    void *(*state_new)(void *);
    void (*state_unref)(void *);
    int (*update_mask)(void *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    int (*key_utf8)(void *, uint32_t, char *, size_t);
    int (*mod_active)(void *, const char *, int);
} xk;

#define AT_WLKEYQ_MAX 256
static struct at_key_event wl_keyq[AT_WLKEYQ_MAX];
static int wl_keyq_n;

/* the key held for the repeat the compositor does not do (the client does it): the key, when the
 * next one is due, and how */
static uint32_t rep_key;              /* X keycode, 0: none */
static uint32_t rep_ch;
static struct timespec rep_next;
static int32_t rep_rate = 25, rep_delay = 600;   /* per second, ms; the compositor says */

static void now_ts(struct timespec *t) { clock_gettime(CLOCK_MONOTONIC, t); }

static bool ts_due(const struct timespec *now, const struct timespec *at)
{
    return now->tv_sec > at->tv_sec || (now->tv_sec == at->tv_sec && now->tv_nsec >= at->tv_nsec);
}

static void ts_add_ms(struct timespec *t, long ms)
{
    t->tv_sec += ms / 1000;
    t->tv_nsec += (ms % 1000) * 1000000L;
    if (t->tv_nsec >= 1000000000L) {
        t->tv_nsec -= 1000000000L;
        t->tv_sec += 1;
    }
}

static void keymap_free(void)
{
    if (xk.state) xk.state_unref(xk.state);
    if (xk.keymap) xk.keymap_unref(xk.keymap);
    xk.state = xk.keymap = NULL;
}

static bool xkb_load(void)
{
    if (xk.tried)
        return xk.context != NULL;
    xk.tried = true;
    xk.lib = dlopen("libxkbcommon.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!xk.lib) {
        hlog("input: libxkbcommon is not available, no text can be typed in the overlay");
        return false;
    }
    *(void **)&xk.context_new = dlsym(xk.lib, "xkb_context_new");
    *(void **)&xk.keymap_new_from_string = dlsym(xk.lib, "xkb_keymap_new_from_string");
    *(void **)&xk.keymap_unref = dlsym(xk.lib, "xkb_keymap_unref");
    *(void **)&xk.state_new = dlsym(xk.lib, "xkb_state_new");
    *(void **)&xk.state_unref = dlsym(xk.lib, "xkb_state_unref");
    *(void **)&xk.update_mask = dlsym(xk.lib, "xkb_state_update_mask");
    *(void **)&xk.key_utf8 = dlsym(xk.lib, "xkb_state_key_get_utf8");
    *(void **)&xk.mod_active = dlsym(xk.lib, "xkb_state_mod_name_is_active");
    if (!xk.context_new || !xk.keymap_new_from_string || !xk.keymap_unref || !xk.state_new ||
        !xk.state_unref || !xk.update_mask || !xk.key_utf8 || !xk.mod_active) {
        hlog("input: libxkbcommon symbols are missing");
    return false;
        }
        xk.context = xk.context_new(0);
        return xk.context != NULL;
}

static uint32_t first_codepoint(const char *buf, int n)
{
    const unsigned char *u = (const unsigned char *)buf;
    uint32_t ch = 0;
    if (n <= 0) return 0;
    if (u[0] < 0x80) ch = u[0];
    else if ((u[0] & 0xe0) == 0xc0 && n >= 2) ch = ((u[0] & 0x1fu) << 6) | (u[1] & 0x3fu);
    else if ((u[0] & 0xf0) == 0xe0 && n >= 3) ch = ((u[0] & 0x0fu) << 12) | ((u[1] & 0x3fu) << 6) | (u[2] & 0x3fu);
    else if ((u[0] & 0xf8) == 0xf0 && n >= 4)
        ch = ((u[0] & 0x07u) << 18) | ((u[1] & 0x3fu) << 12) | ((u[2] & 0x3fu) << 6) | (u[3] & 0x3fu);
    return (ch < 32 || ch == 127) ? 0 : ch;
}

static void kb_keymap(void *d, void *kb, uint32_t format, int32_t fd, uint32_t size)
{
    (void)d; (void)kb;
    keymap_free();
    if (format == 1 /* XKB_V1 */ && size > 0 && xkb_load()) {
        char *text = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (text != MAP_FAILED) {
            xk.keymap = xk.keymap_new_from_string(xk.context, text, 1 /* TEXT_V1 */, 0);
            munmap(text, size);
            if (xk.keymap)
                xk.state = xk.state_new(xk.keymap);
            hlog("input: keyboard layout %s", xk.state ? "loaded" : "could not be read");
        }
    }
    if (fd >= 0)
        close(fd);
}

static void kb_enter(void *d, void *kb, uint32_t serial, void *surface, void *keys)
{
    (void)d; (void)kb; (void)serial; (void)keys;
    st.keyboard_focused = surface != NULL;
}

static void kb_leave(void *d, void *kb, uint32_t serial, void *surface)
{
    (void)d; (void)kb; (void)serial;
    st.keyboard_focused = false;
    if (cap.hooked) {
        st.focus_lost = true;
        st.lost_focus_surface = surface;
    }
    rep_key = 0;
}

static void kb_push(uint32_t code, bool down, uint32_t ch)
{
    if (wl_keyq_n >= AT_WLKEYQ_MAX)
        return;
    wl_keyq[wl_keyq_n].keycode = (uint8_t)code;
    wl_keyq[wl_keyq_n].down = down;
    wl_keyq[wl_keyq_n].ch = ch;
    ++wl_keyq_n;
}

static void kb_key(void *d, void *kb, uint32_t serial, uint32_t time, uint32_t key, uint32_t state)
{
    (void)d; (void)kb; (void)serial; (void)time;
    const uint32_t code = key + 8;   /* the evdev code and the keycode of X and xkb differ by 8 */
    hlog("input: key %u %s", key, state ? "down" : "up");

    if (state == 0) {
        if (rep_key == code)
            rep_key = 0;
        kb_push(code, false, 0);
        return;
    }

    uint32_t ch = 0;
    if (xk.state && !xk.mod_active(xk.state, "Control", 8 /* EFFECTIVE */) &&
        !xk.mod_active(xk.state, "Mod1", 8) && !xk.mod_active(xk.state, "Mod4", 8)) {
        char buf[16];
    ch = first_codepoint(buf, xk.key_utf8(xk.state, code, buf, sizeof(buf)));
        }
        kb_push(code, true, ch);

        if (ch) {   /* the repeat of what types */
            rep_key = code;
            rep_ch = ch;
            now_ts(&rep_next);
            ts_add_ms(&rep_next, rep_delay);
        }
}

static void kb_modifiers(void *d, void *kb, uint32_t serial, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t group)
{
    (void)d; (void)kb; (void)serial;
    if (xk.state)
        xk.update_mask(xk.state, dep, lat, lock, 0, 0, group);
}

static void kb_repeat_info(void *d, void *kb, int32_t rate, int32_t delay)
{
    (void)d; (void)kb;
    if (rate >= 0) {
        /* Wayland uses zero to disable repeat. Cap at 1000 Hz so the
         * millisecond interval in at_input_wl_keys never becomes zero */
        rep_rate = rate > 1000 ? 1000 : rate;
        if (rep_rate == 0)
            rep_key = 0;
    }
    if (delay >= 0) rep_delay = delay;
}

static void (*const keyboard_listener[])(void) = {
    (void (*)(void))kb_keymap,
    (void (*)(void))kb_enter,
    (void (*)(void))kb_leave,
    (void (*)(void))kb_key,
    (void (*)(void))kb_modifiers,
    (void (*)(void))kb_repeat_info,
};


static void rel_relative_motion(void *d, void *r, uint32_t hi, uint32_t lo, int32_t dx, int32_t dy, int32_t udx, int32_t udy)
{
    (void)d; (void)r; (void)hi; (void)lo; (void)udx; (void)udy;
    rel_dx += dx / 256.0;   /* wl_fixed_t */
    rel_dy += dy / 256.0;
}
static void (*const rel_listener[])(void) = { (void (*)(void))rel_relative_motion };

/* the relative pointer of our own wl_pointer, once both it and the manager are there */
static void attach_relative(void)
{
    if (rel_pointer || !rel_manager || !st.pointer)
        return;
    rel_pointer = wl.marshal_flags(rel_manager, 1 /* get_relative_pointer */, &zwp_relative_pointer_v1_interface_def,
                                   wl.get_version(rel_manager), 0, NULL, st.pointer);
    if (rel_pointer) {
        wl.add_listener(rel_pointer, (void (**)(void))rel_listener, NULL);
        hlog("input: reading the relative pointer motion (what a locked pointer moves by)");
    }
}

static void attach_seat_devices(void)
{
    if (!st.seat)
        return;

    if ((seat_caps & WL_SEAT_CAP_POINTER) && !st.pointer) {
        st.pointer = wl.marshal_flags(st.seat, WL_SEAT_GET_POINTER, wl.pointer_interface,
                                      wl.get_version(st.seat), 0, NULL);
        if (st.pointer) {
            wl.add_listener(st.pointer, (void (**)(void))pointer_listener, NULL);
            attach_relative();
        }
    }

    if ((seat_caps & WL_SEAT_CAP_KEYBOARD) && !st.keyboard && wl.keyboard_interface) {
        st.keyboard = wl.marshal_flags(st.seat, WL_SEAT_GET_KEYBOARD, wl.keyboard_interface,
                                      wl.get_version(st.seat), 0, NULL);
        if (st.keyboard)
            wl.add_listener(st.keyboard, (void (**)(void))keyboard_listener, NULL);
    }
}

static void seat_capabilities(void *d, void *seat, uint32_t caps)
{
    (void)d;
    seat_caps = caps;
    if ((caps & WL_SEAT_CAP_POINTER) && !st.pointer) {
        st.pointer = wl.marshal_flags(seat, WL_SEAT_GET_POINTER, wl.pointer_interface,
                                      wl.get_version(seat), 0, NULL);
        if (st.pointer) {
            wl.add_listener(st.pointer, (void (**)(void))pointer_listener, NULL);
            attach_relative();
        }
    } else if (!(caps & WL_SEAT_CAP_POINTER) && st.pointer) {
        if (rel_pointer) { wl.proxy_destroy(rel_pointer); rel_pointer = NULL; }
        wl.proxy_destroy(st.pointer);
        st.pointer = NULL;
        st.inside = false;
        st.buttons = 0;
    }

    if ((caps & WL_SEAT_CAP_KEYBOARD) && !st.keyboard && wl.keyboard_interface) {
        st.keyboard = wl.marshal_flags(seat, WL_SEAT_GET_KEYBOARD, wl.keyboard_interface,
                                       wl.get_version(seat), 0, NULL);
        if (st.keyboard) {
            wl.add_listener(st.keyboard, (void (**)(void))keyboard_listener, NULL);
            hlog("input: reading the keyboard through the private queue");
        }
    } else if (!(caps & WL_SEAT_CAP_KEYBOARD) && st.keyboard) {
        wl.proxy_destroy(st.keyboard);
        st.keyboard = NULL;
        rep_key = 0;
    }
}

static void seat_name(void *d, void *seat, const char *name)
{ (void)d; (void)seat; (void)name; }

static void (*const seat_listener[])(void) = {
    (void (*)(void))seat_capabilities,
    (void (*)(void))seat_name,
};

static void registry_global(void *d, void *registry, uint32_t name, const char *iface,
                            uint32_t version)
{
    (void)d;

    if (strcmp(iface, "zwp_relative_pointer_manager_v1") == 0 && !rel_manager) {
        rel_manager = wl.marshal_flags(registry, WL_REGISTRY_BIND, &zwp_relative_pointer_manager_v1_interface_def,
                                       1, 0, name, zwp_relative_pointer_manager_v1_interface_def.name, 1, NULL);
        attach_relative();
        return;
    }
    if (st.seat || strcmp(iface, "wl_seat") != 0)
        return;

    const uint32_t v = version < 5 ? version : 5;
    st.seat = wl.marshal_flags(registry, WL_REGISTRY_BIND, wl.seat_interface, v, 0,
                               name, ((const struct wl_interface_head *)wl.seat_interface)->name,
                               v, NULL);
    if (st.seat)
        wl.add_listener(st.seat, (void (**)(void))seat_listener, NULL);
}

static void registry_global_remove(void *d, void *registry, uint32_t name)
{ (void)d; (void)registry; (void)name; }

static void (*const registry_listener[])(void) = {
    (void (*)(void))registry_global,
    (void (*)(void))registry_global_remove,
};

// ===============================================================
// Wayland API loading
// ===============================================================

static bool load_library(void)
{
    if (g_tried)
        return wl.marshal_flags != NULL;
    g_tried = true;

    void *lib = dlopen("libwayland-client.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        hlog("input: libwayland-client.so.0 is not available");
        return false;
    }

    rel_get_types[0] = &zwp_relative_pointer_v1_interface_def;
    rel_get_types[1] = dlsym(lib, "wl_pointer_interface");

    #define LOAD(field, sym) *(void **)&wl.field = dlsym(lib, sym)
    LOAD(create_wrapper, "wl_proxy_create_wrapper");
    LOAD(wrapper_destroy, "wl_proxy_wrapper_destroy");
    LOAD(create_queue, "wl_display_create_queue");
    LOAD(queue_destroy, "wl_event_queue_destroy");
    LOAD(set_queue, "wl_proxy_set_queue");
    LOAD(marshal_flags, "wl_proxy_marshal_flags");
    LOAD(add_listener, "wl_proxy_add_listener");
    LOAD(get_version, "wl_proxy_get_version");
    LOAD(proxy_destroy, "wl_proxy_destroy");
    LOAD(dispatch_pending, "wl_display_dispatch_queue_pending");
    LOAD(registry_interface, "wl_registry_interface");
    LOAD(seat_interface, "wl_seat_interface");
    LOAD(pointer_interface, "wl_pointer_interface");
    LOAD(keyboard_interface, "wl_keyboard_interface");
    LOAD(flush, "wl_display_flush");
    #undef LOAD

    if (!wl.create_wrapper || !wl.wrapper_destroy || !wl.create_queue || !wl.queue_destroy ||
        !wl.set_queue || !wl.marshal_flags || !wl.add_listener || !wl.get_version ||
        !wl.proxy_destroy || !wl.dispatch_pending || !wl.registry_interface ||
        !wl.seat_interface || !wl.pointer_interface || !wl.flush) {
        hlog("input: libwayland-client symbols are missing");
    wl.marshal_flags = NULL;
    return false;
        }
        return true;
}

/* The shim (LD_PRELOAD) keeps the pointer from the game from inside its process: it is required */
static bool shim_pointer_block(bool on)
{
    static void (*block)(int);
    static bool looked;
    if (!looked) {
        looked = true;
        *(void **)&block = dlsym(RTLD_DEFAULT, "at_overlay_wl_pointer_block");
    }
    if (!block)
        return false;
    block(on ? 1 : 0);
    return true;
}

static void capture_release(void);
static void teardown(void);

static void display_disconnect_callback(void *display)
{
    pthread_mutex_lock(&g_lock);
    if (st.display == display)
        teardown();
    pthread_mutex_unlock(&g_lock);
}

static void register_disconnect_callback(void)
{
    if (disconnect_callback_registered)
        return;

    typedef void (*register_fn)(void (*)(void *));
    register_fn register_callback = (register_fn)dlsym(
        RTLD_DEFAULT, "at_overlay_wl_register_disconnect_callback");
    if (register_callback) {
        register_callback(display_disconnect_callback);
        disconnect_callback_registered = true;
    }
}

static void teardown(void)
{
    capture_release();
    if (rel_pointer) wl.proxy_destroy(rel_pointer);
    if (rel_manager) wl.proxy_destroy(rel_manager);
    if (st.pointer)  wl.proxy_destroy(st.pointer);
    if (st.keyboard) wl.proxy_destroy(st.keyboard);
    if (st.seat)     wl.proxy_destroy(st.seat);
    if (st.registry) wl.proxy_destroy(st.registry);
    if (st.wrapper)  wl.wrapper_destroy(st.wrapper);
    if (st.queue)    wl.queue_destroy(st.queue);

    memset(&cap, 0, sizeof(cap));
    rel_pointer = rel_manager = NULL;
    rel_dx = rel_dy = 0.0;
    seat_caps = 0;
    keymap_free();
    rep_key = 0;
    wl_keyq_n = 0;
    memset(&st, 0, sizeof(st));
}

__attribute__((destructor)) static void shutdown_wayland_input(void)
{
    if (!disconnect_callback_registered) return;

    typedef void (*unregister_fn)(void (*)(void *));
    unregister_fn unregister_callback = (unregister_fn)dlsym(
        RTLD_DEFAULT, "at_overlay_wl_unregister_disconnect_callback");

    if (unregister_callback)
        unregister_callback(display_disconnect_callback);

    pthread_mutex_lock(&g_lock);
    if (st.display)
        teardown();
    
    pthread_mutex_unlock(&g_lock);
}

static void forget_disconnected_display(void)
{
    if (cap.hooked)
        shim_pointer_block(false);
    memset(&cap, 0, sizeof(cap));
    rel_pointer = rel_manager = NULL;
    rel_dx = rel_dy = 0.0;
    seat_caps = 0;
    keymap_free();
    rep_key = 0;
    wl_keyq_n = 0;
    memset(&st, 0, sizeof(st));
}

static void capture_release(void)
{
    if (cap.hooked) {
        shim_pointer_block(false);
        cap.hooked = false;
    }
}

// ===============================================================
// Connection lifecycle
// ===============================================================

static bool setup(void *display)
{
    register_disconnect_callback();
    st.display = display;
    st.wrapper = wl.create_wrapper(display);
    st.queue = wl.create_queue(display);
    if (!st.wrapper || !st.queue) {
        hlog("input: cannot make a private Wayland event queue");
        goto fail;
    }
    wl.set_queue(st.wrapper, st.queue);

    st.registry = wl.marshal_flags(st.wrapper, WL_DISPLAY_GET_REGISTRY, wl.registry_interface,
                                   wl.get_version(st.wrapper), 0, NULL);
    if (!st.registry) {
        hlog("input: wl_display.get_registry failed");
        goto fail;
    }
    wl.add_listener(st.registry, (void (**)(void))registry_listener, NULL);

    /* Let the game's Wayland event loop deliver registry replies asynchronously */
    if (wl.flush(display) < 0 && errno != EAGAIN) {
        hlog("input: cannot send Wayland registry request");
        goto fail;
    }

    hlog("input: private Wayland queue initialized; waiting for pointer capability");
    return true;

    fail:
    teardown();
    return false;
}

// ===============================================================
// Input polling
// ===============================================================

bool at_input_wl_poll(void *display, struct at_input_state *out)
{
    if (!out || !display)
        return false;

    bool ok = false;

    pthread_mutex_lock(&g_lock);
    if (load_library()) {
        if (st.display && st.display != display) {
            forget_disconnected_display();
            setup_failures = 0;
        }

        /* Retry briefly if the compositor does not answer, but reset after success or a new connection */
        if (!st.display && setup_failures < 5) {
            if (!setup(display))
                ++setup_failures;
            else
                setup_failures = 0;
        }

        if (st.display) {
            wl.dispatch_pending(st.display, st.queue);
            attach_seat_devices();
            if (wl.flush(st.display) < 0 && errno != EAGAIN) {
                hlog("input: cannot flush Wayland input requests");
                forget_disconnected_display();
            }
        }

        if (st.display && st.pointer) {
            if (!pointer_ready_reported) {
                pointer_ready_reported = true;
                hlog("input: reading the pointer through a private Wayland event queue");
            }
                out->x = st.x;
                out->y = st.y;
                out->buttons = st.buttons;
                out->wheel_x = (float)st.wheel_x;
                out->wheel_y = (float)st.wheel_y;
                st.wheel_x = st.wheel_y = 0.0;
                out->same_screen = st.inside;
                out->focus_lost = st.focus_lost;
                out->keyboard_focused = st.keyboard_focused;
                out->lost_focus_surface = st.lost_focus_surface;
                out->keys_valid = false;
                out->modifiers = 0;
                if (xk.state) {
                    if (xk.mod_active(xk.state, "Shift", 8)) out->modifiers |= 1u;
                    if (xk.mod_active(xk.state, "Control", 8)) out->modifiers |= 4u;
                    if (xk.mod_active(xk.state, "Mod1", 8)) out->modifiers |= 8u;
                    if (xk.mod_active(xk.state, "Mod4", 8)) out->modifiers |= 64u;
                }
                out->abs_moved = st.moved;
                if (st.moved)
                    st.locked = false;
                else if (rel_dx != 0.0 || rel_dy != 0.0)
                    st.locked = true;
                st.moved = false;
                out->raw_dx = rel_dx;
                out->raw_dy = rel_dy;
                out->raw_valid = rel_pointer != NULL;
                rel_dx = rel_dy = 0.0;
                ok = true;
        } else {
            ok = false;
        }
    }
    pthread_mutex_unlock(&g_lock);

    return ok;
}

int at_input_wl_keys(void *display, struct at_key_event *out, int max)
{
    int n = 0;
    pthread_mutex_lock(&g_lock);
    if (st.display && st.display == display && st.keyboard) {
        wl.dispatch_pending(st.display, st.queue);

        /* the repeat of a held key that types: a character every 1/rate s after the delay */
        if (rep_key && rep_rate > 0) {
            struct timespec now;
            now_ts(&now);
            while (rep_key && ts_due(&now, &rep_next) && wl_keyq_n < AT_WLKEYQ_MAX) {
                kb_push(rep_key, true, rep_ch);
                ts_add_ms(&rep_next, 1000 / rep_rate);
            }
        }

        while (n < max && n < wl_keyq_n) {
            out[n] = wl_keyq[n];
            ++n;
        }
        if (n < wl_keyq_n)
            memmove(wl_keyq, wl_keyq + n, (size_t)(wl_keyq_n - n) * sizeof(wl_keyq[0]));
        wl_keyq_n -= n;
    }
    pthread_mutex_unlock(&g_lock);
    return n;
}

/* The shim (LD_PRELOAD) puts itself between libwayland and the game's wl_keyboard listener and keeps
 * the keys from it while this is on. Without the shim the game keeps its keys */
bool at_input_wl_block_keys(bool on)
{
    static void (*block)(int);
    static bool looked, warned;
    if (!looked) {
        looked = true;
        *(void **)&block = dlsym(RTLD_DEFAULT, "at_overlay_wl_keyboard_block");
    }
    if (!block) {
        if (on && !warned) {
            warned = true;
            hlog("input: the Wayland keyboard cannot be kept from the game (the overlay launcher is not "
            "in use), it keeps its keys");
        }
        return false;
    }
    block(on ? 1 : 0);
    return true;
}

void at_input_wl_release(void)
{
    pthread_mutex_lock(&g_lock);
    if (st.display) {
        if (rel_pointer) {
            wl.marshal_flags(rel_pointer, 0, NULL, wl.get_version(rel_pointer),
                             WL_MARSHAL_FLAG_DESTROY);
            rel_pointer = NULL;
        }
        if (st.pointer) {
            const uint32_t version = wl.get_version(st.pointer);
            if (version >= 3)
                wl.marshal_flags(st.pointer, 1, NULL, version, WL_MARSHAL_FLAG_DESTROY);
            else
                wl.proxy_destroy(st.pointer);
            st.pointer = NULL;
        }
        if (st.keyboard) {
            const uint32_t version = wl.get_version(st.keyboard);
            if (version >= 3)
                wl.marshal_flags(st.keyboard, 0, NULL, version, WL_MARSHAL_FLAG_DESTROY);
            else
                wl.proxy_destroy(st.keyboard);
            st.keyboard = NULL;
        }
        capture_release();
        st.focus_lost = false;
        st.keyboard_focused = false;
        cap.enter_serial = 0;
        st.inside = false;
        st.buttons = 0;
        rel_dx = rel_dy = 0.0;
    }
    pthread_mutex_unlock(&g_lock);
}

void at_input_wl_idle(void)
{
    pthread_mutex_lock(&g_lock);
    if (st.display && st.queue)
        wl.dispatch_pending(st.display, st.queue);
    pthread_mutex_unlock(&g_lock);
}

/* Convert surface coordinates to swapchain pixels when the surface scale is known */
float at_input_wl_scale(void *wl_surface, unsigned swapchain_width, unsigned swapchain_height)
{
    static float forced = -1.0f;
    if (forced < 0.0f) {
        const char *env = getenv("AT_OVERLAY_WL_SCALE");
        forced = env ? (float)atof(env) : 0.0f;
        if (forced > 0.0f)
            hlog("input: Wayland scale forced to %.2f", forced);
    }
    if (forced > 0.0f)
        return forced;

    typedef uint32_t (*surface_scale_fn)(void *, unsigned, unsigned);
    static surface_scale_fn get_surface_scale;
    static bool looked_up;
    if (!looked_up) {
        looked_up = true;
        *(void **)&get_surface_scale = dlsym(RTLD_DEFAULT, "at_overlay_wl_surface_scale_120");
    }
    if (get_surface_scale) {
        const uint32_t scale_120 = get_surface_scale(wl_surface, swapchain_width, swapchain_height);
        if (scale_120 >= 60 && scale_120 <= 480) {
            const float preferred = (float)scale_120 / 120.0f;
            static float logged_preferred;
            if (preferred != logged_preferred) {
                logged_preferred = preferred;
                hlog("input: game surface scale %.2f", preferred);
            }
            return preferred;
        }
    }

    return 1.0f;
}

// ===============================================================
// Pointer capture
// ===============================================================

bool at_input_wl_capture(void *display, void *game_surface, int width, int height)
{
    (void)game_surface;
    (void)width;
    (void)height;

    pthread_mutex_lock(&g_lock);
    if (!load_library() || !st.display || st.display != display ||
        !st.keyboard_focused || st.focus_lost) {
        pthread_mutex_unlock(&g_lock);
        return false;
    }

    if (!cap.hooked && !shim_pointer_block(true)) {
        hlog("input: the shim is not available, the overlay cannot take the pointer");
        pthread_mutex_unlock(&g_lock);
        return false;
    }

    if (!cap.hooked) {
        cap.hooked = true;
        hlog("input: the shim keeps the pointer from the game");
        /* the game's cursor is on screen: the overlay draws its own, the pointer is over the window already */
        if (st.pointer && st.inside && cap.enter_serial)
            wl.marshal_flags(st.pointer, 0, NULL, wl.get_version(st.pointer), 0, cap.enter_serial, NULL, 0, 0);
        wl.flush(display);
    }

    pthread_mutex_unlock(&g_lock);
    return true;
}
