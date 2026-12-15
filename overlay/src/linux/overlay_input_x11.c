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

// Mouse position, buttons and keys of the game window on X11 (also XWayland)

// Reading is passive: the pointer and the keyboard are queried once per frame
// over a connection of our own, the game's input is not intercepted. Taking the
// mouse away from the game is an explicit grab (at_input_x11_grab), only while
// the overlay is in its interaction mode
// 
// libxcb is loaded with dlopen() and not linked: the layer is also loaded into
// games that do not use X11 at all (native Wayland). xcb is used instead of
// Xlib because an xcb request that fails returns an error to the caller,
// whereas Xlib calls a process-wide error handler whose default terminates the
// game (and replacing that handler would take it away from the game)

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "overlay_input.h"
#include "utils.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <X11/Xlib.h>

/* The few xcb declarations needed (the protocol and the library ABI are
 * stable); written out so that no xcb development headers are required */
typedef struct xcb_connection_t xcb_connection_t;

/* Every xcb request returns a cookie, a struct. The declared return type has to be the
 * struct, not void* or int: on 32-bit x86 a struct comes back through a hidden pointer
 * argument, and a wrong declaration shifts all the arguments and crashes the game */
typedef struct {
    unsigned int sequence;
} xcb_void_cookie_t;

typedef struct {
    unsigned int sequence;
} xcb_query_pointer_cookie_t;

typedef struct {
    uint8_t  response_type;
    uint8_t  error_code;
    uint16_t sequence;
    uint32_t resource_id;
    uint16_t minor_code;
    uint8_t  major_code;
    uint8_t  pad0;
    uint32_t pad[5];
    uint32_t full_sequence;
} at_xcb_generic_error_t;

typedef struct {
    uint8_t  response_type;
    uint8_t  same_screen;
    uint16_t sequence;
    uint32_t length;
    uint32_t root;
    uint32_t child;
    int16_t  root_x;
    int16_t  root_y;
    int16_t  win_x;
    int16_t  win_y;
    uint16_t mask;
    uint8_t  pad0[2];
} at_xcb_query_pointer_reply_t;

typedef struct {
    unsigned int sequence;
} xcb_query_keymap_cookie_t;

typedef struct {
    uint8_t  response_type;
    uint8_t  pad0;
    uint16_t sequence;
    uint32_t length;
    uint8_t  keys[32];
} at_xcb_query_keymap_reply_t;

typedef struct {
    unsigned int sequence;
} xcb_grab_pointer_cookie_t;

typedef struct {
    uint8_t  response_type;
    uint8_t  status;
    uint16_t sequence;
    uint32_t length;
} at_xcb_grab_pointer_reply_t;

typedef struct {
    uint8_t  response_type;
    uint8_t  pad0;
    uint16_t sequence;
    uint32_t length;
    uint8_t  present;
    uint8_t  major_opcode;
    uint8_t  first_event;
    uint8_t  first_error;
} at_xcb_query_extension_reply_t;

typedef struct {
    uint8_t  response_type;
    uint8_t  extension;
    uint16_t sequence;
    uint32_t length;
    uint16_t event_type;
} at_xcb_ge_event_head_t;

#define AT_XCB_GRAB_SUCCESS 0

#define AT_XI_RAW_BUTTON_PRESS 15
#define AT_XI_RAW_BUTTON_RELEASE 16
#define AT_XI_RAW_MOTION 17
#define AT_XI_ALL_MASTER_DEVICES 1

#define AT_XCB_MASK_BUTTON_1 (1u << 8)
#define AT_XCB_MASK_BUTTON_2 (1u << 9)
#define AT_XCB_MASK_BUTTON_3 (1u << 10)

static struct {
    xcb_connection_t *(*connect)(const char *, int *);
    int (*has_error)(xcb_connection_t *);
    void (*disconnect)(xcb_connection_t *);
    xcb_query_pointer_cookie_t (*query_pointer)(xcb_connection_t *, uint32_t);
    at_xcb_query_pointer_reply_t *(*query_pointer_reply)(
        xcb_connection_t *, xcb_query_pointer_cookie_t, at_xcb_generic_error_t **);

    xcb_query_keymap_cookie_t (*query_keymap)(xcb_connection_t *);
    at_xcb_query_keymap_reply_t *(*query_keymap_reply)(
        xcb_connection_t *, xcb_query_keymap_cookie_t, at_xcb_generic_error_t **);

    uint32_t (*generate_id)(xcb_connection_t *);
    xcb_void_cookie_t (*create_pixmap)(xcb_connection_t *, uint8_t, uint32_t, uint32_t, uint16_t, uint16_t);
    xcb_void_cookie_t (*open_font)(xcb_connection_t *, uint32_t, uint16_t, const char *);
    xcb_void_cookie_t (*close_font)(xcb_connection_t *, uint32_t);
    xcb_void_cookie_t (*create_glyph_cursor)(xcb_connection_t *, uint32_t, uint32_t, uint32_t,
        uint16_t, uint16_t, uint16_t, uint16_t, uint16_t, uint16_t, uint16_t, uint16_t);
    xcb_void_cookie_t (*create_cursor)(xcb_connection_t *, uint32_t, uint32_t, uint32_t,
                           uint16_t, uint16_t, uint16_t, uint16_t, uint16_t, uint16_t,
                           uint16_t, uint16_t);
    xcb_void_cookie_t (*free_pixmap)(xcb_connection_t *, uint32_t);
    xcb_grab_pointer_cookie_t (*grab_pointer)(xcb_connection_t *, uint8_t, uint32_t, uint16_t,
                                              uint8_t, uint8_t, uint32_t, uint32_t, uint32_t);
    at_xcb_grab_pointer_reply_t *(*grab_pointer_reply)(
        xcb_connection_t *, xcb_grab_pointer_cookie_t, at_xcb_generic_error_t **);
    xcb_void_cookie_t (*change_active_pointer_grab)(xcb_connection_t *, uint32_t, uint32_t, uint16_t);
    xcb_void_cookie_t (*ungrab_pointer)(xcb_connection_t *, uint32_t);
    int (*flush)(xcb_connection_t *);

    /* XInput2, optional */
    void *(*poll_for_event)(xcb_connection_t *);
    const at_xcb_query_extension_reply_t *(*get_extension_data)(xcb_connection_t *, void *ext);
    void *xi_ext;   /* &xcb_input_id */
    xcb_query_pointer_cookie_t (*xi_query_version)(xcb_connection_t *, uint16_t, uint16_t);
    void *(*xi_query_version_reply)(xcb_connection_t *, xcb_query_pointer_cookie_t, at_xcb_generic_error_t **);
    xcb_void_cookie_t (*xi_select_events)(xcb_connection_t *, uint32_t, uint16_t, const void *);
    xcb_query_pointer_cookie_t (*xi_grab_device)(xcb_connection_t *, uint32_t window, uint32_t time,
                                                 uint32_t cursor, uint16_t deviceid, uint8_t mode,
                                                 uint8_t paired_mode, uint8_t owner_events,
                                                 uint16_t mask_len, const uint32_t *mask);
    void *(*xi_grab_device_reply)(xcb_connection_t *, xcb_query_pointer_cookie_t, at_xcb_generic_error_t **);
    xcb_void_cookie_t (*xi_ungrab_device)(xcb_connection_t *, uint32_t time, uint16_t deviceid);
    xcb_void_cookie_t (*send_event)(xcb_connection_t *, uint8_t propagate, uint32_t destination,
                                    uint32_t event_mask, const char *event);

    xcb_query_pointer_cookie_t (*get_input_focus)(xcb_connection_t *);
    uint8_t *(*get_input_focus_reply)(xcb_connection_t *, xcb_query_pointer_cookie_t, at_xcb_generic_error_t **);
    xcb_query_pointer_cookie_t (*query_tree)(xcb_connection_t *, uint32_t);
    uint8_t *(*query_tree_reply)(xcb_connection_t *, xcb_query_pointer_cookie_t, at_xcb_generic_error_t **);
    xcb_query_pointer_cookie_t (*intern_atom)(xcb_connection_t *, uint8_t, uint16_t, const char *);
    uint8_t *(*intern_atom_reply)(xcb_connection_t *, xcb_query_pointer_cookie_t, at_xcb_generic_error_t **);
    xcb_query_pointer_cookie_t (*get_property)(xcb_connection_t *, uint8_t, uint32_t,
                                               uint32_t, uint32_t, uint32_t, uint32_t);
    uint8_t *(*get_property_reply)(xcb_connection_t *, xcb_query_pointer_cookie_t,
                                   at_xcb_generic_error_t **);

    /* the keymap of the server (the cookie is a struct as the others) */
    xcb_query_pointer_cookie_t (*get_keyboard_mapping)(xcb_connection_t *, uint8_t first_keycode, uint8_t count);
    uint8_t *(*get_keyboard_mapping_reply)(xcb_connection_t *, xcb_query_pointer_cookie_t, at_xcb_generic_error_t **);
} xcb;

/* The characters. The keymap of the server comes over the core protocol (GetKeyboardMapping), the layout
 * (the group) and Shift / Caps Lock from each key event, and libxkbcommon is asked for nothing but the table
 * keysym -> Unicode (it talks to no one). No XKB requests are made on the connection: libxkbcommon-x11
 * crashed inside a 32-bit game under Wine when the keyboard was first taken. Without the library the
 * Latin-1 keys still type, and the keys reach the overlay as before */
static struct {
    uint32_t (*keysym_to_utf32)(uint32_t keysym);
    uint32_t (*keysym_to_upper)(uint32_t keysym);
} xkb;
static bool g_xkb_tried;
#define AT_FIRST_KEYCODE 8
#define AT_KEYCODES      248          /* 8 .. 255 */
static uint32_t *g_keysyms;           /* AT_KEYCODES x g_kpk keysyms, read when the keyboard is taken */
static int g_kpk;                     /* keysyms per keycode */

/* The keys that came while the keyboard was held, for the overlay to take (at_input_x11_keys) */
#define AT_KEYQ_MAX 256
static struct at_key_event g_keyq[AT_KEYQ_MAX];
static int g_keyq_n;
static uint8_t g_previous_keys[32];
static bool g_keys_initialized;

/* a key release that may be the first half of an auto-repeat (a release and a press of the same
 * key at the same time): it is let go of only when the next event is not the press */
static bool g_pend_valid;
static uint8_t g_pend_code;
static uint32_t g_pend_time;

/* The XI2 grab is a fallback when the core pointer grab is unavailable. Raw motion is selected
 * separately on the root window, so the overlay can still track relative movement during a core
 * grab without giving those events to the game (the shim removes the game's raw selection) */
#define AT_XI_VIRTUAL_CORE_POINTER 2
static bool g_xi_grab;       /* the pointer is held by the non-confined XInput2 fallback */
static bool g_xi_grab_broken;
static bool g_raw_blocked;
static bool g_interact_active;
static uint32_t g_root_window;
static uint32_t g_active_window_atom;

static bool g_xi_ready;      /* raw motion events are being delivered to g_conn */
static bool g_xi_tried;
static uint8_t g_xi_opcode;
static double g_raw_dx, g_raw_dy;
static float g_wheel_x, g_wheel_y;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_tried;
static xcb_connection_t *g_conn;

static uint32_t g_system_cursor;  /* X server arrow for games that hide their cursor */
static bool g_grabbed;
static bool g_grab_refused_logged;  /* one line per refusal streak, not one per frame */

/* Raw pointer motion (XInput2) for a game that moves the pointer by itself, the case of a "mouse
 * look" that puts it back in the middle of the window every frame: the position read after
 * that is always the middle, the raw events carry what the hand did. Needs libxcb-xinput;
 * without it the overlay just keeps reading the position */
static void xi_init(uint32_t root)
{
    if (g_xi_tried)
        return;
    g_xi_tried = true;

    void *lib = dlopen("libxcb-xinput.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        /* Steam Runtime / UMU can omit libxcb-xinput from its runtime even when it is installed
         * on the host. Pressure Vessel exposes host libraries under /run/host */
#if defined(__i386__)
        static const char *const host_paths[] = {
            "/run/host/usr/lib/i386-linux-gnu/libxcb-xinput.so.0",
            "/run/host/usr/lib32/libxcb-xinput.so.0",
            "/run/host/usr/lib/libxcb-xinput.so.0",
        };
#else
        static const char *const host_paths[] = {
            "/run/host/usr/lib/x86_64-linux-gnu/libxcb-xinput.so.0",
            "/run/host/usr/lib64/libxcb-xinput.so.0",
            "/run/host/usr/lib/libxcb-xinput.so.0",
        };
#endif
        for (size_t i = 0; i < sizeof(host_paths) / sizeof(host_paths[0]); ++i) {
            lib = dlopen(host_paths[i], RTLD_NOW | RTLD_LOCAL);
            if (lib) {
                hlog("input: loaded XInput from %s", host_paths[i]);
                break;
            }
        }
    }
    void *core = dlopen("libxcb.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib || !core) {
        hlog("input: libxcb-xinput is not available, mouse look games will not work");
        return;
    }
    *(void **)&xcb.poll_for_event = dlsym(core, "xcb_poll_for_event");
    *(void **)&xcb.get_extension_data = dlsym(core, "xcb_get_extension_data");
    xcb.xi_ext = dlsym(lib, "xcb_input_id");
    *(void **)&xcb.xi_query_version = dlsym(lib, "xcb_input_xi_query_version");
    *(void **)&xcb.xi_query_version_reply = dlsym(lib, "xcb_input_xi_query_version_reply");
    *(void **)&xcb.xi_select_events = dlsym(lib, "xcb_input_xi_select_events");
    *(void **)&xcb.xi_grab_device = dlsym(lib, "xcb_input_xi_grab_device");
    *(void **)&xcb.xi_grab_device_reply = dlsym(lib, "xcb_input_xi_grab_device_reply");
    *(void **)&xcb.xi_ungrab_device = dlsym(lib, "xcb_input_xi_ungrab_device");
    if (!xcb.xi_grab_device || !xcb.xi_grab_device_reply || !xcb.xi_ungrab_device)
        g_xi_grab_broken = true;
    if (!xcb.poll_for_event || !xcb.get_extension_data || !xcb.xi_ext || !xcb.xi_query_version ||
        !xcb.xi_query_version_reply || !xcb.xi_select_events) {
        hlog("input: libxcb-xinput symbols are missing");
        return;
    }

    const at_xcb_query_extension_reply_t *ext = xcb.get_extension_data(g_conn, xcb.xi_ext);
    if (!ext || !ext->present) {
        hlog("input: the X server has no XInput extension");
        return;
    }

    at_xcb_generic_error_t *err = NULL;
    void *ver = xcb.xi_query_version_reply(g_conn, xcb.xi_query_version(g_conn, 2, 0), &err);
    free(err);
    if (!ver) {
        hlog("input: XInput 2 is not available");
        return;
    }
    free(ver);

    struct { uint16_t deviceid; uint16_t mask_len; uint32_t mask; } sel = {
        AT_XI_ALL_MASTER_DEVICES, 1, (1u << AT_XI_RAW_MOTION) |
                                    (1u << AT_XI_RAW_BUTTON_PRESS) |
                                    (1u << AT_XI_RAW_BUTTON_RELEASE),
    };
    xcb.xi_select_events(g_conn, root, 1, &sel);
    xcb.flush(g_conn);

    g_xi_opcode = ext->major_opcode;
    g_xi_ready = true;
    hlog("input: raw pointer motion and button events (XInput2) are on");
}

/* A key that went down or up (the event of the grab): into the queue, with the character it types */
static void key_push(uint8_t code, bool down, uint16_t state)
{
    if (g_keyq_n >= AT_KEYQ_MAX)
        return;

    uint32_t ch = 0;
    if (down && g_keysyms && g_kpk > 0 && code >= AT_FIRST_KEYCODE) {
        /* no text for a shortcut (Ctrl, Alt, Super held) */
        if (!(state & ((1u << 2) | (1u << 3) | (1u << 6)))) {
            const uint32_t *row = g_keysyms + (size_t)(code - AT_FIRST_KEYCODE) * (size_t)g_kpk;
            int group = (state >> 13) & 3;
            if (group * 2 + 1 >= g_kpk)
                group = 0;                         /* a layout the table does not reach: the first */
            const bool shift = (state & 1u) != 0, lock = (state & 2u) != 0;
            uint32_t base = row[group * 2];
            uint32_t sym = base;
            if (group * 2 + 1 < g_kpk) {
                const uint32_t up = row[group * 2 + 1];
                if (shift)
                    sym = up ? up : base;
                else if (lock && up && up != base && xkb.keysym_to_upper && xkb.keysym_to_upper(base) == up)
                    sym = up;                      // Caps Lock: the letters, not the digits
            }
            if (!sym)
                sym = row[0];
            if (xkb.keysym_to_utf32)
                ch = xkb.keysym_to_utf32(sym);
            else if ((sym >= 0x20 && sym <= 0x7e) || (sym >= 0xa0 && sym <= 0xff))
                ch = sym;                          // Latin-1 keysyms are their Unicode
            if (ch < 32 || ch == 127)
                ch = 0;                            /* Enter, Backspace... are keys, not characters */
        }
    }
    g_keyq[g_keyq_n].keycode = code;
    g_keyq[g_keyq_n].down = down;
    g_keyq[g_keyq_n].ch = ch;
    ++g_keyq_n;
}

static void key_flush_pending(void)
{
    if (g_pend_valid) {
        key_push(g_pend_code, false, 0);
        g_pend_valid = false;
    }
}

/* Adds what arrived since the last call to g_raw_dx / g_raw_dy, and the keys to the queue */
// ===============================================================
// X11 event collection
// ===============================================================

static void xi_drain(void)
{
    void *ev;
    while ((ev = xcb.poll_for_event(g_conn)) != NULL) {
        const uint8_t *e = (const uint8_t *)ev;
        const at_xcb_ge_event_head_t *head = (const at_xcb_ge_event_head_t *)ev;
        const unsigned type = e[0] & 0x7f;

        const bool raw_button = type == 35 && head->extension == g_xi_opcode &&
            (head->event_type == AT_XI_RAW_BUTTON_PRESS || head->event_type == AT_XI_RAW_BUTTON_RELEASE);
        if ((type == 4 && !g_xi_grab) || raw_button) {
            uint32_t button = e[1];
            if (type == 35) memcpy(&button, e + 16, sizeof(button));
            if (g_interact_active && button <= 3)
                hlog("input: X11 %s button %u observed (%s, raw_block=%d)",
                     (type == 35 && head->event_type == AT_XI_RAW_BUTTON_RELEASE) ? "release" : "press",
                     button, type == 35 ? "XI2 raw" : "core", g_raw_blocked ? 1 : 0);
            /* Wheel releases are not steps. A core grab also delivers the same
             * press as XI2 raw input, so choose one source for each grab mode */
            const bool wheel_press = type == 4 || head->event_type == AT_XI_RAW_BUTTON_PRESS;
            const bool wheel_source = type == 4 || g_xi_grab || !g_grabbed;
            if (g_interact_active && wheel_press && wheel_source) {
                if (button == 4) { g_wheel_y += 1.0f; hlog("input: wheel up received (%s)", type == 35 ? "XInput2 raw" : "X11 button"); }
                else if (button == 5) { g_wheel_y -= 1.0f; hlog("input: wheel down received (%s)", type == 35 ? "XInput2 raw" : "X11 button"); }
                else if (button == 6) { g_wheel_x -= 1.0f; hlog("input: wheel left received (%s)", type == 35 ? "XInput2 raw" : "X11 button"); }
                else if (button == 7) { g_wheel_x += 1.0f; hlog("input: wheel right received (%s)", type == 35 ? "XInput2 raw" : "X11 button"); }
            }
        } else if (type == 2 || type == 3) {   /* KeyPress, KeyRelease: detail, time at 4, state at 28 */
            const uint8_t code = e[1];
            uint32_t time;
            uint16_t state;
            memcpy(&time, e + 4, 4);
            memcpy(&state, e + 28, 2);
            if (type == 3) {
                key_flush_pending();
                g_pend_valid = true;
                g_pend_code = code;
                g_pend_time = time;
            } else {
                if (g_pend_valid && g_pend_code == code && g_pend_time == time)
                    g_pend_valid = false;   /* a repeat: the key stays down, and types again */
                else
                    key_flush_pending();
                key_push(code, true, state);
            }
        } else if (type == 35 /* GenericEvent */ && head->extension == g_xi_opcode &&
                   head->event_type == AT_XI_RAW_MOTION) {
            /* xcb_input_raw_motion_event_t: valuators_len at 22, the data after the 36 bytes of the
             * fixed part: the mask (valuators_len words), then a FP3232 per axis in it (with
             * acceleration), then the same without */
            const uint16_t mask_words = *(const uint16_t *)(e + 22);
            const uint32_t *mask = (const uint32_t *)(e + 36);
            const uint8_t *axes = e + 36 + (size_t)mask_words * 4;

            unsigned index = 0;
            for (unsigned bit = 0; bit < (unsigned)mask_words * 32; ++bit) {
                if (!(mask[bit / 32] & (1u << (bit % 32))))
                    continue;
                const int32_t integral = *(const int32_t *)(axes + (size_t)index * 8);
                const uint32_t frac = *(const uint32_t *)(axes + (size_t)index * 8 + 4);
                const double value = (double)integral + (double)frac / 4294967296.0;
                if (bit == 0)
                    g_raw_dx += value;
                else if (bit == 1)
                    g_raw_dy += value;
                ++index;
            }
        }
        free(ev);
    }
    key_flush_pending();
}

/* The layout side of the keyboard: libxkbcommon's table once, the keymap of the server every time the
 * keyboard is taken (the layouts may have been changed, setxkbmap or the desktop's settings, since) */
// ===============================================================
// Keyboard layout
// ===============================================================

static void keymap_load(void)
{
    if (!g_xkb_tried) {
        g_xkb_tried = true;
        void *lib = dlopen("libxkbcommon.so.0", RTLD_NOW | RTLD_LOCAL);
        if (lib) {
            *(void **)&xkb.keysym_to_utf32 = dlsym(lib, "xkb_keysym_to_utf32");
            *(void **)&xkb.keysym_to_upper = dlsym(lib, "xkb_keysym_to_upper");
        }
        if (!xkb.keysym_to_utf32)
            hlog("input: libxkbcommon is not available, only Latin-1 keys type in the overlay");
    }

    if (!xcb.get_keyboard_mapping || !xcb.get_keyboard_mapping_reply) {
        hlog("input: the keymap cannot be read, no text can be typed in the overlay");
        return;
    }

    at_xcb_generic_error_t *err = NULL;
    uint8_t *r = xcb.get_keyboard_mapping_reply(g_conn, xcb.get_keyboard_mapping(g_conn, AT_FIRST_KEYCODE, AT_KEYCODES), &err);
    free(err);
    if (!r) {
        hlog("input: the keymap of the server could not be read");
        return;
    }
    /* xcb_get_keyboard_mapping_reply_t: byte 1 is the keysyms per keycode, the keysyms follow the 32 bytes */
    const int kpk = r[1];
    free(g_keysyms);
    g_keysyms = NULL;
    g_kpk = 0;
    if (kpk > 0 && kpk <= 32) {
        g_keysyms = (uint32_t *)malloc((size_t)AT_KEYCODES * (size_t)kpk * sizeof(uint32_t));
        if (g_keysyms) {
            memcpy(g_keysyms, r + 32, (size_t)AT_KEYCODES * (size_t)kpk * sizeof(uint32_t));
            g_kpk = kpk;
            hlog("input: keyboard layouts are on (%d keysyms per key)", kpk);
            /* what the key "a" (keycode 38) says in each column: tells which column is which layout */
            const uint32_t *row = g_keysyms + (size_t)(38 - AT_FIRST_KEYCODE) * (size_t)kpk;
            hlog("input: keycode 38 = %x %x %x %x %x %x (columns 0-5)", row[0], kpk > 1 ? row[1] : 0, kpk > 2 ? row[2] : 0,
                 kpk > 3 ? row[3] : 0, kpk > 4 ? row[4] : 0, kpk > 5 ? row[5] : 0);
        }
    }
    free(r);
}

static bool x11_connect(void)
{
    if (g_conn)
        return true;
    if (g_tried)
        return false;
    g_tried = true;

    void *lib = dlopen("libxcb.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        hlog("input: libxcb.so.1 is not available");
        return false;
    }

    *(void **)&xcb.connect             = dlsym(lib, "xcb_connect");
    *(void **)&xcb.has_error           = dlsym(lib, "xcb_connection_has_error");
    *(void **)&xcb.disconnect          = dlsym(lib, "xcb_disconnect");
    *(void **)&xcb.query_pointer       = dlsym(lib, "xcb_query_pointer");
    *(void **)&xcb.query_pointer_reply = dlsym(lib, "xcb_query_pointer_reply");
    *(void **)&xcb.query_keymap        = dlsym(lib, "xcb_query_keymap");
    *(void **)&xcb.query_keymap_reply  = dlsym(lib, "xcb_query_keymap_reply");
    *(void **)&xcb.generate_id         = dlsym(lib, "xcb_generate_id");
    *(void **)&xcb.create_pixmap       = dlsym(lib, "xcb_create_pixmap");
    *(void **)&xcb.change_active_pointer_grab = dlsym(lib, "xcb_change_active_pointer_grab");
    *(void **)&xcb.open_font = dlsym(lib, "xcb_open_font");
    *(void **)&xcb.close_font = dlsym(lib, "xcb_close_font");
    *(void **)&xcb.create_glyph_cursor = dlsym(lib, "xcb_create_glyph_cursor");
    *(void **)&xcb.create_cursor       = dlsym(lib, "xcb_create_cursor");
    *(void **)&xcb.free_pixmap         = dlsym(lib, "xcb_free_pixmap");
    *(void **)&xcb.grab_pointer        = dlsym(lib, "xcb_grab_pointer");
    *(void **)&xcb.grab_pointer_reply  = dlsym(lib, "xcb_grab_pointer_reply");
    *(void **)&xcb.ungrab_pointer      = dlsym(lib, "xcb_ungrab_pointer");
    *(void **)&xcb.flush               = dlsym(lib, "xcb_flush");
    *(void **)&xcb.send_event          = dlsym(lib, "xcb_send_event");
    *(void **)&xcb.poll_for_event      = dlsym(lib, "xcb_poll_for_event");
    *(void **)&xcb.get_input_focus = dlsym(lib, "xcb_get_input_focus");
    *(void **)&xcb.get_input_focus_reply = dlsym(lib, "xcb_get_input_focus_reply");
    *(void **)&xcb.query_tree = dlsym(lib, "xcb_query_tree");
    *(void **)&xcb.query_tree_reply = dlsym(lib, "xcb_query_tree_reply");
    *(void **)&xcb.intern_atom = dlsym(lib, "xcb_intern_atom");
    *(void **)&xcb.intern_atom_reply = dlsym(lib, "xcb_intern_atom_reply");
    *(void **)&xcb.get_property = dlsym(lib, "xcb_get_property");
    *(void **)&xcb.get_property_reply = dlsym(lib, "xcb_get_property_reply");
    *(void **)&xcb.get_keyboard_mapping       = dlsym(lib, "xcb_get_keyboard_mapping");
    *(void **)&xcb.get_keyboard_mapping_reply = dlsym(lib, "xcb_get_keyboard_mapping_reply");
    if (!xcb.connect || !xcb.has_error || !xcb.disconnect ||
        !xcb.query_pointer || !xcb.query_pointer_reply ||
        !xcb.query_keymap || !xcb.query_keymap_reply || !xcb.generate_id ||
        !xcb.create_pixmap || !xcb.create_cursor || !xcb.free_pixmap ||
        !xcb.grab_pointer || !xcb.grab_pointer_reply || !xcb.ungrab_pointer ||
        !xcb.flush) {
        hlog("input: xcb symbols are missing");
        return false;
    }

    xcb_connection_t *conn = xcb.connect(NULL, NULL);
    if (!conn || xcb.has_error(conn)) {
        hlog("input: cannot connect to the X server (DISPLAY=%s)",
             getenv("DISPLAY") ? getenv("DISPLAY") : "(unset)");
        if (conn)
            xcb.disconnect(conn);
        return false;
    }

    g_conn = conn;
    hlog("input: connected to the X server");
    return true;
}

// ===============================================================
// Pointer and keyboard polling
// ===============================================================

bool at_input_x11_poll(uint32_t window, struct at_input_state *out)
{
    if (!out || !window)
        return false;

    bool ok = false;

    pthread_mutex_lock(&g_lock);
    if (x11_connect()) {
        at_xcb_generic_error_t *err = NULL;

        /* both requests go out before either reply is read: one round trip */
        xcb_query_pointer_cookie_t pc = xcb.query_pointer(g_conn, window);
        xcb_query_keymap_cookie_t kc = xcb.query_keymap(g_conn);

        at_xcb_query_pointer_reply_t *r = xcb.query_pointer_reply(g_conn, pc, &err);

        at_xcb_generic_error_t *kerr = NULL;
        at_xcb_query_keymap_reply_t *k = xcb.query_keymap_reply(g_conn, kc, &kerr);
        out->keys_valid = k != NULL;
        if (k) {
            memcpy(out->keys, k->keys, sizeof(out->keys));
            if ((g_grabbed || g_raw_blocked) && g_keys_initialized) {
                for (unsigned code = 8; code < 256; ++code) {
                    const unsigned mask = 1u << (code & 7);
                    const bool down = (k->keys[code >> 3] & mask) != 0;
                    if (down != ((g_previous_keys[code >> 3] & mask) != 0))
                        key_push((uint8_t)code, down, r ? r->mask : 0);
                }
            }
            memcpy(g_previous_keys, k->keys, sizeof(g_previous_keys));
            g_keys_initialized = true;
            free(k);
        }
        free(kerr);

        /* XI_RawMotion is delivered to clients that selected it on the root window;
         * it does not require us to own the pointer grab. Unity may keep warping the
         * pointer to the center when its own grab prevents ours, so these deltas are
         * still needed to move the overlay cursor in that case */
        out->raw_valid = g_xi_ready;
        out->raw_dx = out->raw_dy = 0.0;
        if ((g_xi_ready || g_grabbed) && xcb.poll_for_event) {
            xi_drain();
            out->raw_dx = g_raw_dx;
            out->raw_dy = g_raw_dy;
            g_raw_dx = g_raw_dy = 0.0;
        }
        out->wheel_x = g_wheel_x;
        out->wheel_y = g_wheel_y;
        g_wheel_x = g_wheel_y = 0.0f;

        if (r) {
            g_root_window = r->root;
            out->x = r->win_x;
            out->y = r->win_y;
            out->same_screen = r->same_screen != 0;
            out->modifiers = r->mask;
            out->buttons =
                ((r->mask & AT_XCB_MASK_BUTTON_1) ? AT_INPUT_BUTTON_LEFT : 0) |
                ((r->mask & AT_XCB_MASK_BUTTON_2) ? AT_INPUT_BUTTON_MIDDLE : 0) |
                ((r->mask & AT_XCB_MASK_BUTTON_3) ? AT_INPUT_BUTTON_RIGHT : 0);
            free(r);
            ok = true;
        } else {
            /* a destroyed window or a lost connection, not worth more than a line */
            static bool reported;
            if (!reported) {
                reported = true;
                hlog("input: xcb_query_pointer failed (window 0x%x, error code %d)",
                     window, err ? err->error_code : -1);
            }
            free(err);
        }
    }
    pthread_mutex_unlock(&g_lock);

    return ok;
}

/* A game that draws only when something happens to it (a visual novel waiting for a click) does
 * not draw while the overlay holds the mouse: it is told nothing, and the overlay is drawn in the
 * game's own frames, so it would not move or even show its cursor. This thread watches the
 * pointer while it is held and pokes the game's window with an Expose event when it changed: a
 * game redraws on that */
static pthread_t g_kick_thread;
static bool g_kick_started;
static uint32_t g_kick_window;

static void raw_block(bool on);

static bool is_ancestor(uint32_t ancestor, uint32_t child)
{
    for (int i = 0; child > 1 && i < 32; ++i) {
        if (child == ancestor) return true;
        uint8_t *reply = xcb.query_tree_reply(g_conn, xcb.query_tree(g_conn, child), NULL);
        if (!reply) return false;
        uint32_t root, parent;
        memcpy(&root, reply + 8, 4);
        memcpy(&parent, reply + 12, 4);
        free(reply);
        if (parent == root || parent == child) return false;
        child = parent;
    }
    return false;
}

static bool window_focused(uint32_t window)
{
    /* On XWayland the core input focus may be PointerRoot even while the WM reports
     * the game's top-level window as active. Prefer EWMH's active window in that case;
     * otherwise the watchdog releases our pointer grab every frame while the game is
     * visibly focused */
    if (g_root_window && xcb.intern_atom && xcb.intern_atom_reply &&
        xcb.get_property && xcb.get_property_reply) {
        if (!g_active_window_atom) {
            at_xcb_generic_error_t *atom_error = NULL;
            uint8_t *atom_reply = xcb.intern_atom_reply(g_conn,
                xcb.intern_atom(g_conn, 1, (uint16_t)(sizeof("_NET_ACTIVE_WINDOW") - 1),
                                "_NET_ACTIVE_WINDOW"), &atom_error);
            if (atom_reply) {
                memcpy(&g_active_window_atom, atom_reply + 8, sizeof(g_active_window_atom));
                free(atom_reply);
            }
            free(atom_error);
        }
        if (g_active_window_atom) {
            at_xcb_generic_error_t *property_error = NULL;
            uint8_t *property = xcb.get_property_reply(g_conn,
                xcb.get_property(g_conn, 0, g_root_window, g_active_window_atom,
                                 0, 0, 1), &property_error);
            if (property && property[1] == 32 && property_error == NULL) {
                uint32_t active = 0;
                uint32_t reply_words = 0, value_count = 0;
                memcpy(&reply_words, property + 4, sizeof(reply_words));
                memcpy(&value_count, property + 16, sizeof(value_count));
                if (reply_words >= 1 && value_count >= 1)
                    memcpy(&active, property + 32, sizeof(active));
                free(property);
                if (active > 1)
                    return is_ancestor(window, active) || is_ancestor(active, window);
            } else {
                free(property);
            }
            free(property_error);
        }
    }
    if (!xcb.get_input_focus || !xcb.get_input_focus_reply || !xcb.query_tree || !xcb.query_tree_reply)
        return true;
    uint8_t *reply = xcb.get_input_focus_reply(g_conn, xcb.get_input_focus(g_conn), NULL);
    if (!reply) return false;
    uint32_t focus;
    memcpy(&focus, reply + 8, 4);
    free(reply);
    return focus > 1 && (is_ancestor(window, focus) || is_ancestor(focus, window));
}

static void *kick_main(void *unused)
{
    (void)unused;
    int lx = -1, ly = -1;
    unsigned lmask = ~0u;

    for (;;) {
        struct timespec ts = { 0, 30 * 1000 * 1000 };
        nanosleep(&ts, NULL);

        pthread_mutex_lock(&g_lock);
        if (g_conn && g_grabbed && g_kick_window && !window_focused(g_kick_window)) {
            /* Keep filtering the game's input while edit mode is still requested
             * The next frame releases it through at_input_x11_release() if the user
             * turned edit mode off */
            if (g_xi_grab) xcb.xi_ungrab_device(g_conn, 0, AT_XI_VIRTUAL_CORE_POINTER);
            else xcb.ungrab_pointer(g_conn, 0);
            xcb.flush(g_conn);
            g_grabbed = false;
            g_xi_grab = false;
            g_keys_initialized = false;
            g_keyq_n = 0;
            hlog("input: focus lost, input released");
        }
        if (g_conn && g_grabbed && g_kick_window && xcb.send_event) {
            at_xcb_generic_error_t *err = NULL;
            at_xcb_query_pointer_reply_t *r =
                xcb.query_pointer_reply(g_conn, xcb.query_pointer(g_conn, g_kick_window), &err);
            if (r) {
                if (r->win_x != lx || r->win_y != ly || r->mask != lmask) {
                    lx = r->win_x; ly = r->win_y; lmask = r->mask;

                    /* xcb_expose_event_t: window, x, y, width, height, count */
                    uint8_t ev[32] = { 0 };
                    ev[0] = 12;   /* Expose */
                    memcpy(ev + 4, &g_kick_window, 4);
                    const uint16_t one = 1;
                    memcpy(ev + 12, &one, 2);   /* width */
                    memcpy(ev + 14, &one, 2);   /* height */
                    xcb.send_event(g_conn, 0, g_kick_window, 1u << 15 /* ExposureMask */, (const char *)ev);
                    xcb.flush(g_conn);
                }
                free(r);
            }
            free(err);
        } else {
            lx = ly = -1;
            lmask = ~0u;
        }
        pthread_mutex_unlock(&g_lock);
    }
    return NULL;
}

static uint32_t make_font_cursor(uint16_t glyph)
{
    if (!xcb.open_font || !xcb.close_font || !xcb.create_glyph_cursor)
        return 0;

    const uint32_t font = xcb.generate_id(g_conn);
    const uint32_t cursor = xcb.generate_id(g_conn);
    xcb.open_font(g_conn, font, 6, "cursor");
    xcb.create_glyph_cursor(g_conn, cursor, font, font, glyph, glyph + 1,
                            0, 0, 0, UINT16_MAX, UINT16_MAX, UINT16_MAX);
    xcb.close_font(g_conn, font);
    return cursor;
}

// Keep the Xlib connection alive because it owns the themed cursor resources
static uint32_t load_theme_cursor(const char *name)
{
    static Display *display;
    static Cursor (*load_cursor)(Display *, const char *);
    static int (*sync_display)(Display *, Bool);
    static bool initialized;

    if (!initialized) {
        initialized = true;
        void *xlib = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
        void *xcursor = dlopen("libXcursor.so.1", RTLD_LAZY | RTLD_LOCAL);
        if (xlib && xcursor) {
            Display *(*open_display)(const char *) = dlsym(xlib, "XOpenDisplay");
            sync_display = dlsym(xlib, "XSync");
            load_cursor = dlsym(xcursor, "XcursorLibraryLoadCursor");
            if (open_display && sync_display && load_cursor)
                display = open_display(NULL);
        }
    }
    if (!display)
        return 0;

    const Cursor cursor = load_cursor(display, name);
    if (cursor)
        sync_display(display, False);
    return (uint32_t)cursor;
}

static uint32_t system_cursor(const char *name, uint16_t glyph)
{
    static struct { const char *name; uint32_t cursor; } cache[16];
    for (unsigned i = 0; i < sizeof(cache) / sizeof(cache[0]); ++i) {
        if (cache[i].name && strcmp(cache[i].name, name) == 0)
            return cache[i].cursor;
        if (!cache[i].name) {
            uint32_t cursor = load_theme_cursor(name);
            if (!cursor)
                cursor = make_font_cursor(glyph);
            cache[i].name = name;
            cache[i].cursor = cursor;
            return cursor;
        }
    }
    return 0;
}

void at_input_x11_set_cursor(const char *name, uint16_t glyph)
{
    pthread_mutex_lock(&g_lock);
    if (g_conn && g_grabbed) {
        const uint32_t cursor = system_cursor(name, glyph);
        if (cursor && cursor != g_system_cursor) {
            g_system_cursor = cursor;
            if (!g_xi_grab && xcb.change_active_pointer_grab) {
                xcb.change_active_pointer_grab(g_conn, cursor, 0, 1u << 2);
                xcb.flush(g_conn);
            }
        }
    }
    pthread_mutex_unlock(&g_lock);
}

/* A game that reads its mouse as raw input (XInput2 raw events, what Wine gives a game that registers for it)
 * still gets it while the pointer is grabbed: raw events ignore grabs. The shim (LD_PRELOAD) can take them
 * out of what the game asked for, from inside its process, and put them back. Without it the grab is all
 * there is */
static void raw_block(bool on)
{
    static void (*block)(int);
    static bool looked;
    if (!looked) {
        looked = true;
        *(void **)&block = dlsym(RTLD_DEFAULT, "at_overlay_x11_raw_block");
        if (!block)
            hlog("input: the game's raw mouse input cannot be kept from it (the shim is not in use), a game that reads it keeps it");
    }
    if (!block || g_raw_blocked == on)
        return;
    g_raw_blocked = on;
    block(on ? 1 : 0);
}

// ===============================================================
// Game focus tracking
// ===============================================================

bool at_input_x11_sync_focus(uint32_t window)
{
    if (!window)
        return true;
    static uint32_t checked_window;
    static uint64_t check_again_ns;
    static bool last_focused = true;
    pthread_mutex_lock(&g_lock);
    if (x11_connect()) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        const uint64_t now_ns = (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
        if (checked_window != window || now_ns >= check_again_ns) {
            if (!g_root_window) {
                at_xcb_generic_error_t *err = NULL;
                at_xcb_query_pointer_reply_t *pointer = xcb.query_pointer_reply(
                    g_conn, xcb.query_pointer(g_conn, window), &err);
                free(err);
                if (pointer) {
                    g_root_window = pointer->root;
                    free(pointer);
                }
            }
            last_focused = window_focused(window);
            checked_window = window;
            check_again_ns = now_ns + UINT64_C(50000000); /* 20 Hz focus polling */
            const bool was_blocked = g_raw_blocked;
            /* During in-game editing, at_input_x11_grab() owns the shim's block state
             * Focus polling must not undo it while the overlay is actively taking input */
            if (!g_interact_active)
                raw_block(!last_focused);
            if (was_blocked != g_raw_blocked)
                hlog("input: game %s; %s game pointer input while overlay editing is off",
                     last_focused ? "regained focus" : "lost focus",
                     last_focused ? "restored" : "filtering");
        }
    }
    pthread_mutex_unlock(&g_lock);
    return last_focused;
}

static void kb_ungrab(void)
{
    g_keyq_n = 0;
    g_pend_valid = false;
    g_keys_initialized = false;
}

int at_input_x11_keys(struct at_key_event *out, int max)
{
    int n = 0;
    pthread_mutex_lock(&g_lock);
    while (n < max && n < g_keyq_n) {
        out[n] = g_keyq[n];
        ++n;
    }
    if (n < g_keyq_n)
        memmove(g_keyq, g_keyq + n, (size_t)(g_keyq_n - n) * sizeof(g_keyq[0]));
    g_keyq_n -= n;
    pthread_mutex_unlock(&g_lock);
    return n;
}

// ===============================================================
// Pointer capture
// ===============================================================

bool at_input_x11_grab(uint32_t window)
{
    if (!window)
        return false;

    bool ok = false;

    pthread_mutex_lock(&g_lock);
    if (x11_connect()) {
        g_kick_window = window;
        g_interact_active = true;
        if (!g_kick_started) {
            g_kick_started = pthread_create(&g_kick_thread, NULL, kick_main, NULL) == 0;
            if (g_kick_started)
                pthread_detach(g_kick_thread);
        }
        if (!window_focused(window)) {
            // Keep game input filtered while the request is active, including while
            // the game is temporarily unfocused. The shim works inside the game and
            // does not grab system shortcuts from the desktop
            if (!g_raw_blocked) {
                keymap_load();
                g_keys_initialized = true;
            }
            raw_block(true);
            ok = false;
        } else {
            if (!g_system_cursor)
                g_system_cursor = system_cursor("left_ptr", 68);
            if (!g_xi_tried) {
                at_xcb_generic_error_t *qerr = NULL;
                at_xcb_query_pointer_reply_t *q =
                    xcb.query_pointer_reply(g_conn, xcb.query_pointer(g_conn, window), &qerr);
                if (q) {
                    xi_init(q->root);
                    free(q);
                }
                free(qerr);
            }

            /* The first attempt may have needed the non-confined XI2 fallback to make the shim
             * release a grab already held by the game. Drop that temporary grab now and retry
             * the core pointer grab; the shim keeps the game's replacement grabs deferred */
            if (g_grabbed && g_xi_grab) {
                xcb.xi_ungrab_device(g_conn, 0 /* XCB_CURRENT_TIME */, AT_XI_VIRTUAL_CORE_POINTER);
                xcb.flush(g_conn);
                g_grabbed = false;
                g_xi_grab = false;
            }

            // Show a server cursor and let it leave the game window
            int status = -1;
            at_xcb_generic_error_t *core_err = NULL;
            const uint32_t grab_window = window;
            at_xcb_grab_pointer_reply_t *core = xcb.grab_pointer_reply(g_conn,
                xcb.grab_pointer(g_conn, 0, grab_window, 1u << 2 /* ButtonPressMask */, 1 /* async */, 1 /* async */,
                                 0 /* no confinement */, g_system_cursor, 0), &core_err);
            status = core ? core->status : -1;
            g_xi_grab = false;
            free(core);
            free(core_err);

            if (status != AT_XCB_GRAB_SUCCESS && g_xi_ready && !g_xi_grab_broken) {
                if (status >= 0 && !g_grab_refused_logged)
                    hlog("input: core pointer grab returned %d; trying XInput2", status);
                const uint32_t mask = (1u << AT_XI_RAW_MOTION) | (1u << AT_XI_RAW_BUTTON_PRESS) |
                                      (1u << AT_XI_RAW_BUTTON_RELEASE);
                at_xcb_generic_error_t *xi_err = NULL;
                uint8_t *xi = xcb.xi_grab_device_reply(g_conn,
                    xcb.xi_grab_device(g_conn, window, 0, g_system_cursor, AT_XI_VIRTUAL_CORE_POINTER,
                                       1 /* async */, 1 /* async */, 0 /* owner_events */, 1, &mask), &xi_err);
                if (xi) {
                    status = xi[8];
                    g_xi_grab = (status == AT_XCB_GRAB_SUCCESS);
                    free(xi);
                } else {
                    hlog("input: the XInput2 fallback grab failed (error %d)",
                         xi_err ? xi_err->error_code : -1);
                    g_xi_grab_broken = true;
                }
                free(xi_err);
            }

            if (status == AT_XCB_GRAB_SUCCESS) {
                if (!g_grabbed) {
                    hlog("input: pointer grabbed (window 0x%x, %s)", window,
                         g_xi_grab ? "XInput2 fallback, not confined" : "not confined");
                    if (!g_xi_grab) {
                        at_xcb_generic_error_t *position_error = NULL;
                        at_xcb_query_pointer_reply_t *position = xcb.query_pointer_reply(
                            g_conn, xcb.query_pointer(g_conn, window), &position_error);
                        if (position) {
                            hlog("input: cursor after grab: root (%d,%d), game-local (%d,%d)",
                                 position->root_x, position->root_y, position->win_x, position->win_y);
                            free(position);
                        }
                        free(position_error);
                    }
                    keymap_load();
                }
                g_grabbed = true;
                raw_block(true);
                g_kick_window = window;
                ok = true;
            } else {
                static const char *const names[] = { "Success", "AlreadyGrabbed",
                    "InvalidTime", "NotViewable", "Frozen" };
                if (g_grabbed || !g_grab_refused_logged)
                    hlog("input: pointer grab refused: %s",
                         status >= 0 && status < 5 ? names[status] : "request failed");
                g_grab_refused_logged = true;
                g_grabbed = false;
                g_xi_grab = false;
                kb_ungrab();
                if (!g_raw_blocked) {
                    keymap_load();
                    g_keys_initialized = true;
                }
                raw_block(true);
            }
            if (ok)
                g_grab_refused_logged = false;
        }
    }
    pthread_mutex_unlock(&g_lock);

    return ok;
}

// ===============================================================
// Input release
// ===============================================================

void at_input_x11_release(void)
{
    pthread_mutex_lock(&g_lock);
    if (g_interact_active && g_kick_window) {
        g_interact_active = false;
    }
    if (g_conn) {
        kb_ungrab();
    }
    if (g_conn && g_grabbed) {
        if (g_xi_grab)
            xcb.xi_ungrab_device(g_conn, 0, AT_XI_VIRTUAL_CORE_POINTER);
        else
            xcb.ungrab_pointer(g_conn, 0);
        xcb.flush(g_conn);
        g_grabbed = false;
        g_xi_grab = false;
        hlog("input: pointer released");
    }
    if (g_conn)
        raw_block(false);
    pthread_mutex_unlock(&g_lock);
}
