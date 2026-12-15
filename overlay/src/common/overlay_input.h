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

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* How the layer learned about the window the game presents to */
enum at_native_window_kind {
    AT_NATIVE_NONE = 0,
    AT_NATIVE_XLIB = 1, /* VK_KHR_xlib_surface */
    AT_NATIVE_XCB  = 2, /* VK_KHR_xcb_surface  */
    AT_NATIVE_WAYLAND = 3 /* VK_KHR_wayland_surface */
};

#define AT_INPUT_BUTTON_LEFT   1u
#define AT_INPUT_BUTTON_RIGHT  2u
#define AT_INPUT_BUTTON_MIDDLE 4u

struct at_input_state {
    bool keyboard_focused;
    bool focus_lost;
    void *lost_focus_surface;
    int      x, y;        /* pointer position inside the window, in pixels */
    uint32_t buttons;     /* AT_INPUT_BUTTON_* */
    float    wheel_x, wheel_y; /* scroll since the preceding poll */
    bool     same_screen;
    uint16_t modifiers;   /* X11 modifier state (Shift, Control, Alt, Super) */

    uint8_t  keys[32];    /* bitmap of the keys held down, indexed by X keycode */
    bool     keys_valid;

    /* Movement since the previous poll from the XInput2 raw events, which a game moving the
     * pointer itself (XWarpPointer back to the window's centre every frame, "mouse look")
     * does not fake. raw_valid is false when XInput2 is not available */
    double   raw_dx, raw_dy;
    bool     raw_valid;

    /* Wayland: an absolute position came since the previous poll. With the pointer locked (a shooter)
     * none does, and the overlay's cursor moves by raw_dx / raw_dy alone */
    bool     abs_moved;
};

/* X keycode of Esc (the evdev code + 8 every current X11 / XWayland keymap uses) */
#define AT_KEYCODE_ESCAPE 9

static inline bool at_input_key_down(const struct at_input_state *st, unsigned keycode)
{
    return st->keys_valid && keycode < 256 && (st->keys[keycode >> 3] & (1u << (keycode & 7)));
}

/* Linux, X11 / XWayland (overlay_input_x11.c) */

/* Pointer and keys, read only */
bool at_input_x11_poll(uint32_t window, struct at_input_state *out);

/* Takes the pointer away from the game. While grabbed the
 * game receives no pointer events at all and the cursor is invisible, so the overlay draws
 * its own. Returns false when the grab was refused (the game holds one itself) */
bool at_input_x11_grab(uint32_t window);
void at_input_x11_set_cursor(const char *name, uint16_t glyph);

/* Keep an unfocused game's input isolated from the desktop pointer, even when
 * the overlay's in-game interaction mode is off. Returns whether it is focused */
bool at_input_x11_sync_focus(uint32_t window);

/* A key observed while the overlay handles input: the X
 * keycode, whether it went down, and the character it types with the layout that is on (0: none,
 * a control key or a shortcut) */
struct at_key_event {
    uint8_t  keycode;
    uint8_t  down;
    uint32_t ch;
};

/* Takes the keys that came since the last call; returns how many (at most max) */
int at_input_x11_keys(struct at_key_event *out, int max);

/* Gives everything back; safe to call at any time */
void at_input_x11_release(void);

/* Linux, Wayland (overlay_input_wayland.c). The pointer comes from a wl_pointer of our own on the
 * game's connection, whose events are collected in a private queue. out->same_screen means "the
 * pointer is over the game's windows"; x, y are in surface coordinates. Returns false when it
 * cannot be read */
bool at_input_wl_poll(void *wl_display, struct at_input_state *out);

/* The keys of the keyboard (our own wl_keyboard), as at_input_x11_keys gives them: the X keycode
 * (the evdev code + 8), down or up, and the character. The repeat of a held key is made here */
int at_input_wl_keys(void *wl_display, struct at_key_event *out, int max);

/* Keeps the keys from the game (on) or gives them back. It is the shim that does it, from inside
 * the game's process; false when the shim is not there */
bool at_input_wl_block_keys(bool on);

/* Blocks the game's pointer through the shim, or uses a transparent subsurface when
 * the shim is unavailable. Width and height are in logical surface units */
bool at_input_wl_capture(void *wl_display, void *wl_surface, int width, int height);

/* Factor from the pointer's coordinates (logical units) to the swapchain's pixels */
float at_input_wl_scale(void *wl_surface, unsigned swapchain_width, unsigned swapchain_height);

/* Drops everything created on the game's connection (it may be about to go) */
void at_input_wl_release(void);
void at_input_wl_idle(void);

/* Shortcut used to end interaction while the keyboard is captured */
void at_input_set_edit_shortcut(uint8_t keycode, uint8_t modifiers);

#ifdef __cplusplus
}

/* overlay_input_feed.cpp: the interaction mode on top of the above. Called once per frame
 * before ImGui::NewFrame(); does nothing unless the app asked for the mouse (overlay_interact.h) */
struct ImGuiIO;
void at_input_feed(ImGuiIO& io, int native_kind, uint32_t native_window,
                   void* wl_display, void* wl_surface, unsigned width, unsigned height);
void at_input_update_cursor(int native_kind);
#endif
